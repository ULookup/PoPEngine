// 按进程角色加载配置、初始化日志并装配服务。
// 主线程等待退出信号，并负责有序停机和报告启动错误。

#include "apps/process.h"

#include <pthread.h>
#include <signal.h>

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#ifdef POP_BUILD_CLUSTER
#include "engine/cluster/worker_admin.h"
#endif
#ifdef POP_BUILD_SESSIONS
#include "engine/session/economy.h"
#include "engine/session/endpoints.h"
#include "engine/session/platform_rpc.h"
#include "engine/session/region_rpc.h"
#include "godogs/combat_delivery.h"
#include "godogs/foot_state.h"
#include "services/assets/delivery.h"
#include "services/auth/auth_backend.h"
#include "services/auth/auth_http.h"
#include "services/market/market.h"
#include "services/season/authority.h"
#include "services/season/season.h"
#endif
#include "engine/core/config.h"
#include "engine/core/log.h"
#include "engine/net/control_endpoints.h"
#include "engine/net/realtime.h"
#include "engine/scene/map_config.h"
#include "services/game_worker.h"
#include "storage/database_access.h"

namespace pop {
namespace {

// 一个进程角色及其负责启停的服务名，用于装配和生命周期日志。
struct Assembly {
  const char* m_role;                   // 配置与日志共用的角色名。
  std::vector<const char*> m_services;  // 按启动顺序排列的服务名。
};

// 将入口选定的角色映射到固定服务组。
Assembly Services(Role role) {
  switch (role) {
    case Role::Gateway:
      return {"gateway", {"GatewayService"}};
    case Role::GameWorker:
      return {"game_worker", {"PlayerService", "SceneService"}};
    case Role::Platform:
      return {"platform",
              {"AuthService", "SocialService", "ChatService", "MailService",
               "MarketService", "MatchService", "LeaderboardService"}};
    case Role::Control:
      return {"control", {"WorldCoordinator"}};
  }
  throw std::logic_error("unknown role");
}

// 取得唯一的 --config 路径；各角色使用同一启动约定。
std::string ConfigPath(int argc, char** argv) {
  if (argc != 3 || std::string_view(argv[1]) != "--config") {
    throw std::runtime_error("usage: --config <path>");
  }
  return argv[2];
}

}  // namespace

int RunProcess(Role role, int argc, char** argv) {
  auto assembly = Services(role);
  bool logging_ready = false;  // 初始化前的错误直接写 stderr。
  try {
    auto config = LoadConfig(ConfigPath(argc, argv), assembly.m_role);
    if (role == Role::GameWorker && (config.m_sessions || config.m_regions))
      DatabaseAccess::Disable();

    // 后续启动的线程继承信号屏蔽设置，由主线程统一等待停机信号。
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &signals, nullptr) != 0) {
      throw std::runtime_error("cannot block shutdown signals");
    }

    const auto instance = StartLogging(assembly.m_role, config.m_logEntries);
    logging_ready = true;

    // 业务通道先构造，保证异常退出时也晚于所有后台执行器释放。
    std::unique_ptr<NetworkListener> persistence;
    SceneEconomyFactory economy;
#ifndef POP_BUILD_SESSIONS
    if (config.m_regions)
      throw std::runtime_error("region simulation requires POP_BUILD_SESSIONS");
#endif
#ifdef POP_BUILD_SESSIONS
    std::unique_ptr<MarketWorker> market, player_market;
    std::unique_ptr<SeasonDelivery> season, player_season;
    std::unique_ptr<AssetDelivery> asset_delivery;
    std::unique_ptr<CombatDelivery> combat;
    std::unique_ptr<NetworkListener> regions;
    if (config.m_regions) {
      regions = StartRegions(config, instance);
      if (config.m_regions->m_listen)
        assembly.m_services = {"RegionSimulation"};
    }
    bool assets_enabled = false;
    if (config.m_sessions && role == Role::GameWorker) {
      persistence = ConnectPlatform(*config.m_sessions);
      assets_enabled = PlatformAssetsEnabled();
      if (FootEnabled() && std::getenv("GODOGS_MINING"))
        combat = std::make_unique<CombatDelivery>(instance);
      LOG_INFO("event=platform_connected asset_delivery={}", assets_enabled);
    } else if (config.m_sessions && role == Role::Platform) {
      if (!config.m_sessions->m_storageOnly) {
        market = StartMarketCoordinator();
        season = StartSeasonDelivery(false);
      }
      if (config.m_sessions->m_persistence) {
        asset_delivery = StartAssetDelivery("");
        player_market = StartMarketWorker("");
        player_season = StartSeasonDelivery(true);
        persistence =
            ListenPersistence(*config.m_sessions, config.m_network.m_limits,
                              bool(asset_delivery));
        LOG_INFO(
            "event=persistence_ready services=character,assets,world,combat");
      }
    }
    if (role == Role::GameWorker &&
        std::ranges::any_of(config.m_spaces, [](const SpaceConfig& space) {
          return space.m_scene && space.m_scene->m_economyEnabled;
        })) {
      if (!config.m_cluster || !assets_enabled)
        throw std::invalid_argument(
            "durable effects require world ownership and asset delivery");
      economy = CreateSceneEconomyFactory(instance);
    }
#endif
    std::unique_ptr<GameWorker> worker;
    std::unique_ptr<NetworkListener> admin;
    if (role == Role::GameWorker &&
        !(config.m_regions && config.m_regions->m_listen)) {
      if (config.m_cluster) {
#ifdef POP_BUILD_CLUSTER
        LOG_INFO("event=worker_warming artifact={}",
                 config.m_cluster->m_artifact);
        worker = std::make_unique<GameWorker>(config, SimulationFactory{}, true,
                                              std::move(economy));
        admin = StartWorkerAdmin(config, instance, *worker);
#else
        throw std::runtime_error("cluster config requires POP_BUILD_CLUSTER");
#endif
      } else {
        worker = std::make_unique<GameWorker>(config);
      }
    }

    const auto& network = config.m_network;
    std::shared_ptr<GatewaySessionService> sessions;
    std::vector<std::unique_ptr<NetworkListener>> session_listeners;
#ifdef POP_BUILD_SESSIONS
    std::shared_ptr<AuthBackend> auth;
    if (config.m_sessions) {
      const auto& settings = *config.m_sessions;
      switch (role) {
        case Role::Platform:
          if (settings.m_storageOnly) break;
          if (settings.m_seasonAuthority) {
            session_listeners.push_back(StartSeasonAuthority(
                *settings.m_seasonAuthority, network.m_limits));
          }
          auth = std::make_shared<AuthBackend>();
          session_listeners.push_back(
              ListenAuth(settings, network.m_limits, auth));
          break;
        case Role::Gateway:
          sessions = CreateGatewaySessions(settings);
          break;
        case Role::Control:
          if (settings.m_mapAuthority)
            session_listeners.push_back(
                ListenMapAuthority(*settings.m_mapAuthority, network.m_limits));
          session_listeners.push_back(
              ListenAdmissionControl(settings, network.m_limits, instance));
          break;
        case Role::GameWorker:
          session_listeners.push_back(
              ListenScene(settings, network.m_limits, instance, *worker));
          session_listeners.push_back(ListenPlayer(
              settings, network.m_limits, instance, *worker, assets_enabled));
          break;
      }
    }
#else
    if (config.m_sessions)
      throw std::runtime_error("sessions requires POP_BUILD_SESSIONS");
#endif
    const auto& service_config = network.m_service;
    std::unique_ptr<NetworkListener> listener;
    if (const auto* gateway = std::get_if<GatewayNetwork>(&service_config)) {
      listener = StartRealtimeGateway(*gateway, network.m_limits, sessions);
    } else if (const auto* scene = std::get_if<SceneNetwork>(&service_config)) {
      listener = StartSceneIngress(*scene, network.m_limits, instance, *worker,
                                   config.m_cluster.has_value());
    } else if (const auto* platform =
                   std::get_if<PlatformNetwork>(&service_config)) {
#ifdef POP_BUILD_SESSIONS
      listener = StartPlatformHealth(platform->m_http, network.m_limits, auth);
#else
      listener = StartPlatformHealth(platform->m_http, network.m_limits);
#endif
    } else if (const auto* control =
                   std::get_if<ControlNetwork>(&service_config)) {
      listener =
          StartControlRpc(control->m_rpc, control->m_tls, network.m_limits);
    }

    for (auto service : assembly.m_services) {
      LOG_INFO("event=service_start service={}", service);
    }
    LOG_INFO("event=ready");

    int signal = 0;
    if (sigwait(&signals, &signal) != 0) {
      throw std::runtime_error("sigwait failed");
    }

    listener.reset();
    session_listeners.clear();
    admin.reset();
    if (worker) {
      worker->stop();
      worker.reset();
    }
#ifdef POP_BUILD_SESSIONS
    economy = {};
    regions.reset();
    combat.reset();
    persistence.reset();
    player_market.reset();
    player_season.reset();
    season.reset();
    market.reset();
    asset_delivery.reset();
#endif
    for (auto it = assembly.m_services.rbegin();
         it != assembly.m_services.rend(); ++it) {
      LOG_INFO("event=service_stop service={}", *it);
    }
    LOG_INFO("event=stopped signal={}", signal);
    StopLogging();
    return 0;
  } catch (const std::exception& error) {
    if (logging_ready) {
      LOG_ERROR("event=error reason={}", error.what());
    } else {
      std::cerr << "role=" << assembly.m_role
                << " event=error reason=" << error.what() << '\n';
    }
    StopLogging();
    return 1;
  }
}

}  // namespace pop
