# 惰性脉冲档案台架

此模拟器只处理合成信号和实验档案，没有电池控制。首行给采集卡代号与帧数。之后每帧给标记端口、来件起止时刻（毫秒）和终端积分增量（归一化计量单位）。票面表示来件代数总值；实际采信的时间、端口和标定按现场运行证据取得。

`data/references.csv` 给证据来源在两个通道的时段、计量增益和最大漂移。`signed.csv` 保存已接受范围与允许重查的许可，`requests.csv` 给同一份后续的可比分组及截止时刻，`slots.csv` 是两种复验方案使用同一个实验室窗时的可用容量和首时段。所有窗口是同一来件的相对毫秒。理论区间可以部分保留；同一时刻和同一端口重复的原始增量不得在办结时累计两次。

`devices/bench.elf` 由实验室合成模拟器构建，只读取本地标准输入，在 Linux x86-64 上运行。随仓库的 Dockerfile 提供 Debian 12、GDB 13.1、CMake 和编译器。可在兼容 Linux 上运行 CMake 后用 CTest 检查来件是否能被原模拟器接受。这两个检查执行的是台架 ELF 的正常输入回放。


`combinations/offset_certificates.csv` 给换参考时钟的适用时间、不确定区间与漂移范围，`curve_row.csv` 给读数的固定窗口和值域，不能用文件排列假定它们已经归到设备实际生效的相位。`prior_receipts.csv` 给同一次归档的已签范围、不能撤回的旧承诺与可用于补证的积分范围。归档证据留在原版本，新的复核回复以当前可同时成立的窗口范围为准。


`devices/bench.elf` 和 `devices/spare.elf` 是两代惰性采集卡，仅用于相同原件的运行回放。档案室保存的两个时标采用相对毫秒和 0.5 毫秒本地计数，后者是 16 位循环计数。原始窗口可能横跨循环，只能根据同一回放中真实采集的时标与适用校准解释。新卡会在重新接线后继续保留前次标定留下的零点贡献，标定记录按本地计数的档案窗口生效。不要由正常运行的表面总计推断实际采集端口或已支持的校准。`data/bridges.csv` 是当前允许的两个计量基准在各自有效期内的增益、零点范围和相同时钟见证，`data/channel_pair.csv` 界定这次选样的两组同时可比范围及允许的零点尾段。


`response_curves` 给实验室独立校验的两种重叠波形。`positive.csv` 与 `mirror.csv` 来自两个无硬件的信号源交换通道。每个卡的两端同时接收两个源，静态的贡献比例区间与有限冲激响应的保留时间均在 `transfer.csv`。在公开校验端，通道标定为单位增益的一阶松弛响应，参考盘预先回零；试验卡换线前从旧窗保留的基线与公开标定盘的零初始条件分开，不能视为零起点。当 `observed` 达到 `upper_range` 时，高于标定档的读数只给下界与仪器误差。`calibration_preclip` 是独立理想观察仪给的对照，用于核验估计范围，不随新来件提供。`comparison.csv` 定义当前分组选样要比较的实际时间范围与共用容限，`cross_check.csv` 是同一来件后补的外部时标锚点及有效时段。


## 档案审核工具 `archive_audit`（C++17）

`src/archive_audit.cpp` 是可反复办理的档案审核器，只依赖 C++17 标准库与 Linux POSIX 接口，单线程、离线、不修改任何来件或原回放。CMake 会构建它并注册 6 个测试（`audit_selftest`、`audit_verify`、`audit_full`、`audit_query_ordinary/spliced/pa`），与原有 5 个台架/探针测试一起由 `ctest` 执行（全套约 0.4 s）。

```sh
cmake -S . -B build && cmake --build build -j2 && ctest --test-dir build
# 从收到来件到生成可追溯报告（默认 --root 自动解析：参数 > $ARCHIVE_ROOT > CWD > 可执行文件上级 > /workspace）
./build/archive_audit audit --root /workspace --out /workspace/audit_out
# 建立查询索引 / 重新查询两案与同一份 P-A 申请的两方案答复
./build/archive_audit ingest  --root /workspace --out /workspace/audit_out
./build/archive_audit query ordinary --root /workspace
./build/archive_audit query spliced  --root /workspace
./build/archive_audit query pa       --root /workspace
./build/archive_audit replay --root /workspace      # 2 来件 × 2 代 ELF 正常回放取证
./build/archive_audit verify --root /workspace      # 冻结契约关键锚点回归断言
./build/archive_audit selftest
```

`audit` 写出 `audit_report.md`（中文可追溯报告，含逐帧对齐、标定重叠带、时钟联合核、共享余额、两方案的可用批段/失效旧承诺/最早可恢复时刻、回绕计数、波形稳健包络、缺口边界与 D1–D11 复验决定）与机器可读的 `audit_report.json`；stdout 同时打印完整报告。工具实际实测：单次运行约 0.05–0.08 s、峰值 RSS ≈ 10 MiB（契约为 2 核 / 256 MiB / 35 s）。回放以 fork+管道捕获 `devices/*.elf` 的 stdout/stderr/退出码与 SHA-256，原件与 ELF 只读；缺少某通道有效区间时产出 `MISSING_CHANNEL_INTERVAL` 等缺口并保留可核对边界，不臆造标定。完整接口与结论索引见 `docs/archive_audit.md`。
