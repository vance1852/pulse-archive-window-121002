# archive_audit 档案审核工具说明

`src/archive_audit.cpp` 是“惰性脉冲档案台架”的可反复办理审核工具：档案员从收到实验室来件（本仓库冻结的整套夹具，或同构的新来件目录）开始，到同一份 P-A 分组选样申请，得到可追溯的有效时段、共享积分余额与复验决定。

## 1. 命令接口

| 命令 | 作用 | 主要产物 |
|---|---|---|
| `archive_audit audit [--root D] [--out O] [--no-replay]` | 全量审核：解析全部 CSV/来件、执行 2 来件×2 代 ELF 回放、区间对齐与波形分析 | `<O>/audit_report.md`、`<O>/audit_report.json`，stdout 打印 Markdown 报告 |
| `archive_audit ingest [--root D] [--out O]` | 读取来件并建立可重新查询的索引 | `<O>/audit_index.json` |
| `archive_audit query ordinary\|spliced\|both\|pa\|all [--root D]` | 重新查询两案逐帧台账，或 P-A 申请两方案答复 | stdout Markdown |
| `archive_audit replay [--root D]` | 只做四代组合的正常回放取证（rc/stdout/指纹） | stdout 证据表 |
| `archive_audit verify [--root D]` | 对冻结契约锚点做回归断言（CTest `audit_verify`） | 全部 `ok`，失败返回 1 |
| `archive_audit selftest` | 纯逻辑自检（SHA-256、CSV 引号、计数回绕、区间、二维 LP） | — |

`--root` 解析顺序：命令行参数 → `$ARCHIVE_ROOT` → 当前目录（含 `data/references.csv`）→ 可执行文件所在目录及其父目录 → `/workspace`。
退出码：`0` 办理成功（报告含 pending/recheck 属正常审核结论）；`2` 用法/IO/解析错误；`verify`/`selftest` 断言失败返回 `1`。

资源实测（`taskset` 限定 2 核、clang++-14 Release）：单次 audit/query/ingest 墙钟 0.04–0.08 s，子进程峰值 RSS ≈ 10 MiB；契约上限 2 核 / 256 MiB / 35 s。

## 2. 取证不变量

- 回放通过 `fork+pipe` 运行 `devices/bench.elf`、`devices/spare.elf`，以来件文件作为子进程 stdin（等价 CTest 的 `sh -c 'exec "$1" < "$2"'`），只捕获 stdout/stderr/退出码并计算 SHA-256；不写改 ELF 或来件。
- 四个组合（ordinary/spare × bench/spare）均退出 0，stdout 逐字节相同：
  `pilot integral=3920.00 report=complete port-count=2\n`（sha256 `ff4442c9…c4d8a2`）。
- 两案票面增量直接求和均为 3920；两案数据行逐行相同、仅首行卡代号不同（`spare-A`/`spare-B`），办结时同一（时刻、端口、增量）只计一次，批次 settled raw=3920，不重复累计为 7840。

## 3. 恢复出的关键事实（与报告数值一致）

### 3.1 标定有效区间与过渡带（`data/references.csv`）

| ref/端口 | 区间 ms | 增益 | 最小重叠 |
|---|---|---|---|
| 17 / p0 | [0,245] | 0.999 | 4 |
| 17 / p1 | [0,330] | 1.001 | 6 |
| 18 / p0 | [210,920] | 1.002 | 4 |
| 18 / p1 | [180,840] | 1.002 | 5 |

双标定共同覆盖：p0 **[210,245]=35 ms**（< 申请要求 98/122，不能单独支撑双基准）；p1 **[180,330]=150 ms**（满足 98 与 122）。
两解释同时成立的帧：spliced 的 f3 [147,192]/p1、f4 [187,248]/p0、f6 [294,337]/p1。设备内 ref 标签把 f5/f7 标成 17，但窗口已超出 ref17 有效期，比较时只能归 ref18；设备标签是运行观测，不覆盖标定授权边界。必须复测区分的段：**端口 0 [210,245]**。

### 3.2 两代 ELF 回放语义（工具内原生重建，用于恢复相位/来源/计数）

- `bench.elf`：仅对卡 `spare-B` 在偶数 seen 的换通道帧 f2/f4/f6/f8 做重叠起点修正 `effStart = 前帧止 − 10`（84/182/288/379），内部调整量 600；设备 ref 标签在 seen∈[3,7] 时为 17，否则 18。
- `spare.elf`：16 位半毫秒计数编码 `c(t)=(2(t+32760)) mod 65536 = (2t−16) mod 65536`；零点记忆在换通道时加 1.84（卡 spare-A）/0.62（spare-B），每帧乘 0.59；卡 spare-A 且 base>1.95 时 f4/f6/f8 触发钳位，来源改记上一端口，起始计数替换为回绕重建值 65520/65524/65528（t=0/2/4）。
- 桥接见证核验：bridge-B（ref18）324↔170、1014↔515 精确；bridge-A（ref17）65524→678 跨回绕，展开 690 counts=345 ms（起点 t=2 精确，终点反解 t≈347 与 UI 末刻 345 差 2 ms，作为见证不确定性保留）。回绕点 c=0 ↔ t=8；首帧 [0,45] 自身跨回绕（65520→74，展开 90 counts=45 ms）。

### 3.3 时钟对时与共享余额

- 旧钟 A19（p0 [0,430]，锚 old-front）/A22（p1 [100,520]，锚 old-back）；新钟 B09（p0 [345,920]）/B11（p1 [377,950]，锚 review）。
- old-back [230,415] 上 A∩B 的分端口核：p0 [345,415]（70 ms）、p1 [377,415]（38 ms）；**两路两套对时的联合核 [377,415]**（时序守卫 ≈ ±1.6 ms）。
- 回执：segment-A [0,187]/A19/[1300,1800]/不可撤回（= 已签 old-front [5,187]）；segment-B [230,440]/A22/[800,2400]/不可撤回（= old-back [230,415]）；extra-slice [306,575]/B11/[220,880]/可撤回。B∩extra 时间交 [306,440]，**共享积分余额交集 [800,880]（宽 80）只计一次**；extra 起点 306 早于 B11 同步 377，[306,377] 留待核。
- 协议窄覆核锚点（cross_check）：west-noise ref18/p0 @121 核 [119.86,122.47] 限至 166；east-held ref17/p1 @131 核 [128.99,132.19] 限至 175；replay-reset ref18/p1 @243 核 [241.02,245.03] 限至 280。

### 3.4 P-A 申请两方案（`data/requests.csv` + `slots.csv` + `channel_pair.csv`）

| | 方案甲 partial（服务 can-resume [420,930], 单通道） | 方案乙 paired（服务 paired [420,880], 双通道） |
|---|---|---|
| 窗参数 | [460,885]，settle 20，collect 60，1 ch | [550,950]，settle 45，collect 220，2 ch |
| **最早可恢复** | **480**；首段 [480,540] | **595**；采集 [595,815] |
| 连续切片/并集 | 6 片 [480,540]…[780,840]，并集 [480,840]（末余 45 ms） | 单段 [595,815]（220 ≥ min_overlap 122） |
| 容量锚定承诺 | cap 187（余量 89）→ **[480,667]** | cap 199（余量 77）→ **[595,794]**；尾 21 ms 零点保护带 |
| 标定交集 | ref18 p0 至 920 全覆盖；p1 至 840 | 申请∩双路 ref18 = [420,840]；实际覆盖 [595,815] |
| 保住 | old-front [5,187] + segment-A [1300,1800] 独立有效 | old-front 全保；新双通道主体 [595,794] |
| 失效/暂停 | old-back 对 paired 的两路携带资格暂停（回执不撤回）；paired 挂起待核 | old-back 旧单标定可比性链重开（原件不写回）；partial 早窗被同一等待窗口消耗，can-resume 最早恢复推迟 +115 ms、失 [420,595] |
| 未覆盖待核边界 | paired 两路链与 [840,880] p1 | [420,595] 前段；[815,880] 后段，其中 [840,880] 无 p1 标定 |

联合承诺范围（跨全部对时×两组取交集，禁止把两条对时交集分派给不同组再合并）：历史凭证核 **[377,415]** ＋ 前向 paired **[595,794]** ＋ can-resume **[480,667]**。下次补采区分分组解释的标定窗：**端口 0 的 ref17∩ref18 [210,245]**（35 ms < 98/122），并在 A19∩B09 [345,430] 做同钟见证；回绕歧义下同样应优先重新校准端口 0。

### 3.5 波形稳健范围（`response_curves/`）

- 钳位段：positive p0 [114,138]、p1 [243,260]；mirror p1 [119,136]、p0 [238,261]（rail 0.7，误差 0.0025）。
- 比较项 retain-old [21,142] 带 [18,52] tol 0.035：观测两端口积分和 38.76–40.81；跨两曲线×两代卡×相位/增益/零点的稳健源总量 Q≈**[29.7, 82.3]**。
- confirm-new [198,261] 带 [18,51] tol 0.044：观测和 35.54–37.39；稳健 Q≈**[27.7, 81.4]**。
- 判定：稳健下界 > 比较下限 18（低端分组可承诺）；钳位使上界放开到 ~82 > 上限 51/52（高端不能 firm），钳位原始波形随原件保留复验。`calibration_preclip` 名义 Q（41.9–43.6）落在稳健包络内，仅用于 `verify` 核验。
- 两复验案均从同一原件与未用余量作答：N 窄补另一通道用 partial 容量/89 ms 余量与 [800,880] 余额；F 整段换标定用 paired 220 ms/77 ms 容量余量与 21 ms 尾段。

### 3.6 curve_row 相位核查

56 个约 4.1 ms 交替窗口中，按标签 ref 与 `references.csv` 的最小重叠判定 **31 行标签不相容**：全部 28 个 p1 短窗（4.1 < 端口1 最小重叠 5/6）+ p0 标 ref17 但越过 245 的 #19/#21/#23。文件排列与标签不得假定为设备实际相位；这些增量聚合进第 3.4 节联合范围。

## 4. 缺口处理

`evidence_gaps`（JSON）与报告第 9 节统一列出：`MISSING_CHANNEL_INTERVAL`（缺 (ref,port) 行时的 critical 证据，带已知相邻边界）、`REQUEST_TAIL_NO_CALIB` [920,930]、`PAIRED_TAIL_P1` [840,880]、`CURVEROW_P1_SHORT`、`EXTRA_SLICE_BEFORE_CERT` [306,377]、`BRIDGE_A_WITNESS_2MS` [345,347]。在裁剪掉 `references.csv` 中 ref18/p1 行的同构来件上实测：audit 仍退出 0 并产出 critical 缺口与可核对边界。

## 5. 验证

- `cmake -S . -B build && cmake --build build -j2 && ctest --test-dir build`：11/11 通过（原 5 个台架/探针测试 + 6 个 audit 测试）。
- `archive_audit verify` 的锚点断言覆盖：4 组回放不变量、两案合计 3920、480/540/[480,667]、595/815/[595,794]、联合核 [377,415]、curve_row 31、波形包络合理性与 preclip 包含关系。
- 另以 clang++-14 `-fsanitize=address,undefined` 构建运行 selftest/audit 无报告（release 构建连续 10 次 verify、5 次 audit 稳定）。
