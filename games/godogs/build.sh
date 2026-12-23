#!/usr/bin/env bash
# 从 PoPEngine 仓库根目录构建游戏，沿用开发机依赖，产物与历史构建分开。
set -eu
cd "$(dirname "$0")/../.."
export PATH="$HOME/.local/bin:$PATH" VCPKG_ROOT="${VCPKG_ROOT:-$HOME/tools/vcpkg}"
cmake --preset linux-gcc -B build/godogs \
  -DVCPKG_INSTALLED_DIR="$PWD/build/linux-gcc/vcpkg_installed" \
  -DVCPKG_MANIFEST_INSTALL=OFF \
  -DPOP_BUILD_SESSIONS=ON -DPOP_BUILD_CLUSTER=ON -DPOP_BUILD_DATA=ON \
  -DPOP_ARGON2_INCLUDE_DIR="$PWD/build/deps/argon2/include" \
  -DPOP_ARGON2_LIBRARY=/usr/lib/x86_64-linux-gnu/libargon2.so.1 \
  -DMsQuic_INCLUDE_DIR="$PWD/build/deps/msquic/include" \
  -DMsQuic_LIBRARY="$PWD/build/deps/msquic/lib/libmsquic.so" \
  -DPOP_NGINX_EXECUTABLE="$PWD/build/phase2-deps/nginx/usr/sbin/nginx" \
  -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="-O1 -g0 -DNDEBUG"
cmake --build build/godogs -j "${GODOGS_BUILD_JOBS:-3}" --target \
  game_worker gateway control platform cluster_store cluster_worker scene_fixtures
