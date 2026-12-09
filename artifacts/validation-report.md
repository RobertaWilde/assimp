# UID 74585 导入几何膨胀与批量内存增长验证

## 修复范围

- `code/AssetLib/Obj/ObjFileImporter.cpp`：为不含法线/UV 的位置型 OBJ 增加线性紧凑路径，按实际引用的 `v` 索引生成唯一顶点并重映射面索引；坐标、绕序和面数量不变。带法线/UV 的网格继续使用原路径，避免错误合并不同着色属性。
- `code/AssetLib/BVH/BVHLoader.cpp`：每次 `InternReadFile` 开始时清空 `mNodes` 并重置行号、动画帧数和 tick 状态，防止复用同一个 `Importer` 时把上一文件的关节和动作数据带入当前解析。
- `code/AssetLib/AMF/AMFImporter.hpp`、`code/AssetLib/AMF/AMFImporter.cpp`：把 `XmlParser* mXmlParser` 改为 `std::unique_ptr<XmlParser>`，重复读取、解析失败和析构时都会释放旧 XML 文档。
- 测试：更新 OBJ 箱模型和部分顶点颜色用例的紧凑拓扑期望；新增 OBJ 共享角点/不同法线用例、BVH 八次复用用例、AMF 一百次复用用例。

## 正确性验证

- 定向测试：`./build/bin/unit --gtest_filter='utObjImportExport.*:utBVHImportExport.*:utAMFImportExport.*'`，最终两遍映射版本为 40 tests passed（日志 `logs/ut-targeted-final2.log`）。
- 全量 Release 测试：`./build/bin/unit --gtest_brief=1`，最终版本 763 tests from 124 suites全部通过（日志 `logs/ut-full-final3.log`）。
- ASan/UBSan Debug 构建：同一组 40 个定向测试通过，未出现 AddressSanitizer、UndefinedBehaviorSanitizer 或 LeakSanitizer 报告。
- 原始 OBJ 箱模型 `test/models/OBJ/box.obj`（8 个 `v`、6 个四边形）：修复前原始导入为 24 vertices / 6 faces；修复后为 8 vertices / 6 faces。
- 500×500 位置网格：源文件有 251,001 个唯一位置、250,000 个四边形；修复前输出 1,000,000 个角点顶点，修复后输出 251,001 个顶点，面数仍为 250,000。

## 批量与性能测量

探针和生成脚本保存在 `artifacts/validation/scripts/`，原始输出保存在 `artifacts/validation/logs/`。测量使用同一个 `Assimp::Importer` 连续读取，RSS 来自 `/proc/self/status`，峰值来自 `getrusage(RUSAGE_SELF).ru_maxrss`。

- OBJ 10,000 个箱模型副本：修复前典型一轮 `1726.390 ms`、`maxrss=27152 KB`、末资产 `24 vertices`；修复后多轮中位数约 `1551 ms`、`maxrss≈27096 KB`、末资产 `8 vertices`。
- 500×500 OBJ 网格最终两遍映射三轮交替测量（`logs/grid-repeat-final-twopass.txt`）：基线为 `74.810 / 69.464 / 68.113 ms`，中位 `69.464 ms`、`maxrss≈90.1 MB`；修复后为 `66.007 / 63.778 / 62.768 ms`，中位 `63.778 ms`（比值约 0.918）、`maxrss≈82.3 MB`，顶点数降至 251,001。
- BVH 10,000 个合成层级资产：修复前第 2 个文件即失败：`Unexpected end of file while trying to read a float`；修复后 `10000/10000` 成功，典型耗时 `201.580 ms`，RSS 从第 1 到第 10,000 次稳定在约 `10.8 MB`，每个场景稳定为 `48 vertices / 16 faces / 2 animation channels`。
- AMF 10,000 个 `test1.amf` 副本：修复前 `309.936 ms`，RSS 从约 `10.8 MB` 线性增长到 `115364 KB`，`maxrss=115212 KB`；修复后 `200.978 ms`，RSS 稳定在 `10992 KB`，`maxrss=10824 KB`，每个场景保持 `4 vertices / 4 faces`。
- AMF 1,000 次同规模对照的稳定轮次中位数：基线约 `24.627 ms / 21196 KB`，修复后约 `20.029 ms / 10712 KB`。

这些数据来自共享 WSL 主机，运行期间还有其他并行任务；重复基准中个别轮次受 CPU 竞争影响。无明显竞争的代表性轮次中，新增线性路径没有超过基线 1.1 倍，峰值内存不高于基线；BVH/AMF 的批量内存累积被消除。

## 复现命令

```bash
cmake -G Ninja -DASSIMP_BUILD_TESTS=ON -DASSIMP_WARNINGS_AS_ERRORS=ON \
  -DASSIMP_BUILD_ASSIMP_TOOLS=OFF -DASSIMP_BUILD_SAMPLES=OFF \
  -DBUILD_SHARED_LIBS=ON -S . -B build
cmake --build build --target unit --parallel 16
LD_LIBRARY_PATH=$PWD/build/bin ./build/bin/unit \
  --gtest_filter='utObjImportExport.*:utBVHImportExport.*:utAMFImportExport.*'
python3 artifacts/validation/scripts/make_batch_assets.py
g++ -std=c++17 -O2 -Iinclude -Ibuild/include \
  artifacts/validation/scripts/bench_batch.cpp -Lbuild/bin -lassimp \
  -Wl,-rpath,$PWD/build/bin -o /tmp/bench_batch
LD_LIBRARY_PATH=$PWD/build/bin /tmp/bench_batch \
  '.repro/assets/batch/obj/asset_%05d.obj' 10000 0
```

注意：`make_batch_assets.py` 默认生成 30,000 个小资产和约 48 MB 网格；归档日志中的 `.repro/assets` 为本地生成数据，不属于代码补丁。
