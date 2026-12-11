#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
cmake --build build --target unit geometry_collision_sync_bench --parallel 16
./build/bin/unit --gtest_filter='utGeometryCollisionSync.*'
./build/bin/geometry_collision_sync_bench 10000 16 3 500
