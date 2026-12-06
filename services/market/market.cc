// 在 Platform 的有界业务执行器校验市场请求，并从市场主写库返回订单实际进度。
#include "services/market/market.h"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cstdlib>
#include <string_view>

#include "services/assets/repository.h"

namespace pop {
namespace {
// 服务端分配的交易、批次和物品实例均使用小写十六进制标识。
bool IsStableId(std::string_view id) {
  return id.size() == 32 &&
         id.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

// 按游戏提供的报价规则提交请求，查询和取消沿用已知订单号。
bool Valid(const market::Command& cmd) {
  using C = market::Command;
  if (cmd.action() == C::LIST) return true;
  if (cmd.action() == C::QUERY)
    return cmd.order_id().empty() ? cmd.request_id() != 0
                                  : IsStableId(cmd.order_id());
  if (!cmd.request_id()) return false;
  if (cmd.action() == C::CREATE)
    return cmd.order_id().empty() && cmd.item_id() && cmd.quantity() &&
           cmd.price() && cmd.currency_id() &&
           (cmd.instance_id().empty() || IsStableId(cmd.instance_id()));
  return (cmd.action() == C::BUY || cmd.action() == C::CANCEL) &&
         IsStableId(cmd.order_id());
}

// 只把持久订单的公开字段交给客户端，托管属性与预留凭据留在服务端。
market::Order ReadOrder(const YAML::Node& src) {
  market::Order order;
  order.set_order_id(src["trade"].as<std::string>());
  order.set_state(src["state"].as<std::string>());
  order.set_seller(src["seller"].as<Id>());
  order.set_buyer(src["buyer"].as<Id>());
  order.set_item_id(src["item"].as<Id>());
  order.set_quantity(src["amount"].as<Id>());
  order.set_currency_id(src["currency"].as<Id>());
  order.set_price(src["price"].as<Id>());
  order.set_custody_id(src["custody"].as<std::string>());
  order.set_individual(src["individual"].as<int>() != 0);
  order.set_cursor(src["cursor"].as<Id>());
  return order;
}
}  // namespace

market::Result ExecuteMarket(Id character, const market::Command& cmd) {
  market::Result result;
  const auto* enabled = std::getenv("POP_MARKET_ENABLED");
  if (!enabled || std::string_view(enabled) != "1") {
    result.set_code("DISABLED");
    return result;
  }
  if (!character || !Valid(cmd)) {
    result.set_code("INVALID");
    return result;
  }
  try {
    auto reply = YAML::Load(AssetScalar(
        AssetDomain::World, "CALL pop_market_command(?,?,?,?,?,?,?,?,?,?,?)",
        {market::Command::Action_Name(cmd.action()), std::to_string(character),
         std::to_string(cmd.request_id()), cmd.order_id(),
         std::to_string(cmd.item_id()), std::to_string(cmd.quantity()),
         std::to_string(cmd.currency_id()), std::to_string(cmd.price()),
         cmd.instance_id(),
         cmd.action() == market::Command::CREATE ? NewAssetId() : "",
         std::to_string(cmd.after())}));
    result.set_code(reply["code"].as<std::string>());
    for (const auto& row : reply["orders"])
      *result.add_orders() = ReadOrder(row);
    std::ranges::sort(*result.mutable_orders(), {}, &market::Order::cursor);
  } catch (const std::exception&) {
    result.Clear();
    result.set_code("UNKNOWN");
  }
  return result;
}
}  // namespace pop
