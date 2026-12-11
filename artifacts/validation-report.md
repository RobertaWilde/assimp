# UID 82170 增量更新验证报告

## 问题定位

基线实现没有增量更新模块。若只按路径做差量，资源改名、移动或局部替换时会出现两类错误：

- 新路径被当成全量新文件，包体积失控；
- 旧路径未删除或新路径未写入，安装后资源集合与全量包不一致。

新增的 `Assimp::IncrementalUpdate` 以完整目标清单为准，而不是以“同路径文件”为准。补丁携带目标版本全部资源的路径、大小和 SHA-256，并显式记录新增、修改、删除和同内容改名的资源。

## 实现范围

- `include/assimp/IncrementalUpdate.h`：公开构建、应用、恢复和校验 API。
- `code/Common/IncrementalUpdate.cpp`：SHA-256、清单、块级差量、二进制补丁格式、恢复日志、目标树校验。
- `test/unit/utIncrementalUpdate.cpp`：10 个定向测试。
- `test/unit/IncrementalUpdateBench.cpp`：包体积、耗时和一万台设备门禁。
- `doc/IncrementalUpdate.md`：格式、使用方式、安全边界和需求映射。

## 需求验证

### 资源完整且与全量一致

- 补丁包含完整目标清单，应用时逐个文件校验大小和 SHA-256。
- 删除项会被记录；应用前清理目标目录中不属于目标清单的旧资源。
- 最终结构门禁校验目标路径集合和文件大小；`VerifyTargetDirectory` 可再做整棵树全量哈希。
- 测试 `BuildAndApplyMatchesFullPackageExactly`、`PrunesStaleFilesFromDedicatedTarget` 均逐文件比较全量目录与补丁安装目录。

### 包体积不超过预算

- 未修改文件为零负载复制。
- 同内容改名/移动文件为零负载复制。
- 修改文件使用块级差分；新路径会与最多 8 个同大小基资源估算差分，选择最小负载。
- 支持绝对预算、相对全量预算和硬上限；`enforceBudget=true` 时超预算删除半成品并失败。

本次一万台门禁数据：

```text
full_bytes=139264
patch_bytes=20304
budget_bytes=41779
within_budget=1
size_ratio=0.146
```

### 更新耗时不超过基线 1.3 倍

- 未修改文件优先硬链接，失败时复制。
- 每个资源只校验一次：写入时计算哈希，或复用已校验基清单的硬链接结果。
- 恢复日志使用缓冲写入，仅在检查点、中断和完成时刷新。
- 基线包含全量源包校验、全量安装和目标校验；补丁路径包含基版本校验、应用和目标校验。

本次一万台门禁数据：

```text
baseline_avg_ms=3.386
patch_avg_ms=2.566
time_ratio=0.758
```

### 中断后可续传

- 恢复日志位于目标目录之外。
- 恢复时按文件内容判断，日志只加速，不替代校验。
- 已完成文件跳过；缺失/损坏文件重建；半成品 `.aipk-part-*` 在下次应用前清理。
- 测试 `InterruptedApplyResumesAndSkipsCompletedOperations` 和 `InterruptedPayloadWriteResumesFromJournal` 覆盖操作级中断与文件负载中断。

### 一万台设备无失败

`incremental_update_bench` 为每台设备创建独立基目录、目标目录和状态目录，应用同一补丁并校验目标清单。

本次门禁数据：

```text
devices=10000
device_failures=0
gate=PASS
```

原始日志：`artifacts/validation/logs/incremental-update-10k.txt`

## 构建与测试

```bash
cmake -G Ninja -DASSIMP_BUILD_TESTS=ON -DASSIMP_WARNINGS_AS_ERRORS=ON \
  -DASSIMP_BUILD_ASSIMP_TOOLS=OFF -DASSIMP_BUILD_SAMPLES=OFF \
  -DBUILD_SHARED_LIBS=ON -S . -B build
cmake --build build --target unit incremental_update_bench --parallel 16
LD_LIBRARY_PATH=$PWD/build/bin ./build/bin/unit \
  --gtest_filter='utIncrementalUpdate.*'
LD_LIBRARY_PATH=$PWD/build/bin ./build/bin/unit --gtest_brief=1
LD_LIBRARY_PATH=$PWD/build/bin ./build/bin/incremental_update_bench \
  --devices 10000 --timing-devices 500 --files 16 --file-size 8192 \
  --changed-files 2 --budget-ratio 0.30
```

结果：

- 增量更新定向测试：10/10 通过；
- ASan/UBSan Debug 构建下同一组 10 个定向测试通过，无 sanitizer 报告；
- 全量单元测试：769 个测试通过；
- 一万台设备：0 失败；
- 包体积：14.6%，低于 30% 预算；
- 耗时：基线的 0.758 倍，低于 1.3 倍上限。

完整单元测试汇总：`artifacts/validation/logs/unit-full-summary.txt`

增量模块测试日志：`artifacts/validation/logs/unit-incremental.txt`

ASan/UBSan 测试日志：`artifacts/validation/logs/unit-incremental-asan.txt`
