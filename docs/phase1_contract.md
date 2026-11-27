# 阶段 1 内部契约（第 2 轮修复）

依据：`REVIEW_phase1.md`。接口头文件是唯一的约定来源；本文解释行为。任何一方不得改别人的文件或接口；发现接口不够用，先在交回说明里写明，自己在本侧用最小办法绕过。

## 1. 日志（JournalStore，RecoveryJournal.*）
- 磁盘文件是唯一权威。所有写入都是“加锁 → 读盘 → 合并 → 原子写 → 解锁”，**绝不**用内存内容整份覆盖。
- 锁：`Local\StageDeck_Jrnl_<规范化全路径小写的 FNV-1a 64 位十六进制>` 命名互斥体，等待最多 3000 ms；WAIT_ABANDONED 视为拿到锁。拿不到锁返回 Busy，调用方不得动窗口。
- 锁只在读改写期间持有，**恢复窗口时不持锁**。恢复完用 `removeIfSame`：磁盘上该条目与我当时读到的逐字段相同才删除。
- 格式仍叫 V2：
  `STAGEDECK_JOURNAL_V2 <count> <payloadCrc> <generation> <snapOrigState> <headerCrc>`，
  `ENTRY <seq> ... <lineCrc>`，`END <count> <payloadCrc>`。headerCrc 覆盖头部其余字段。generation 每次写入 +1。
- ENTRY 增加 threadId、类名（百分号编码）、hiddenRect（我们放置后的矩形）、appliedBits（我们加上的扩展样式位）。
- 读到 Damaged：先把原文件复制为 `<path>.corrupt.<yyyymmdd-hhmmss>-<pid>-<n>`（不覆盖已有），可信条目并入新写入；归档失败则返回 ArchiveFailed，禁止写入和隐藏。
- IoError：禁止隐藏。snapOrigState 只有头部 CRC 正确且 END 一致才可信；恢复时先比对当前值，相同就不调用 SPI。SPI 读写通过可替换的函数指针，单元测试不得碰真实系统设置。
- 打开读取要带 FILE_SHARE_READ|WRITE|DELETE。临时文件名带 pid 和序号。
- 默认路径：`%LOCALAPPDATA%\StageDeck\recovery_v2_S<会话>[_<tag>].txt`。

## 2. 恢复单个窗口（幂等，可被主进程与看门狗并发执行）
顺序：校验身份（hwnd、pid、启动时间、threadId、类名，任一取不到就 SkippedUnverifiable 并保留条目）→ 判断是否仍是我们造成的状态 → 先恢复可见性 → 再恢复样式 → 再恢复位置 → 回读。
- 仍是我们造成的状态：
  - LayeredTransparent：当前有 LAYERED 且 TRANSPARENT，并且 GetLayeredWindowAttributes 成功且 alpha==0（完整状态）；或者原本没有 LAYERED、当前有我们加的位、GetLayeredWindowAttributes 失败（半完成状态，**只清位，不调 SetLayeredWindowAttributes**）。
  - Offscreen：当前矩形与 hiddenRect 相等，或与所有显示器都不相交。
  - 都不是 → AlreadyFine：不动窗口，删除条目。
- 任何路径调用 SetLayeredWindowAttributes 之前，必须先 GetLayeredWindowAttributes 成功；唯一例外是隐藏时对“原本没有 LAYERED”的窗口刚加上 LAYERED 之后。ULW 永不调用。
- 样式只改 `appliedBits` 里的位，不整份覆盖。
- 可见性优先：先 SetLayeredWindowAttributes 还原 alpha/key/flags（不依赖目标消息泵），再清 TRANSPARENT/LAYERED。
- 无响应窗口：SetWindowLongPtr、SetWindowPlacement、SetWindowPos 一律经 runWithTimeout（每窗口 600 ms）；SetWindowPos 用 SWP_ASYNCWINDOWPOS|SWP_NOACTIVATE。超时 → FailedLive，保留条目，继续下一个窗口。所有窗口先做完可见性，再做样式和位置。
- 没动过位置的窗口不调用 SetWindowPlacement / SetWindowPos。动过的才移回；普通窗口只用 SetWindowPos，不用 SetWindowPlacement。
- 已被程序自己隐藏（不可见）的窗口不加 SWP_SHOWWINDOW。
- 移回后若与所有工作区的交集不足 `min(宽,120)×min(高,60)`，夹到最近显示器的工作区。
- 分级：可见性恢复成功但位置差 >2 px 记 RestoredInexact，算成功、删除条目、写日志；可见性没恢复才算 FailedLive。

## 3. 隐藏单个窗口（WindowMover::hideWindow）
拒绝条件：dry-run、无响应、管理员、防截屏、最小化、不可见、已是 LAYERED+TRANSPARENT+alpha0、GetWindowPlacement 失败、取不到启动时间、item.pid 与实际 pid 不同、`canHide` 回调返回 false（没有看门狗保护）。
顺序：capture → 写日志（upsert，hiddenRect/appliedBits 在写之前就算好）→ 重新核对窗口未变 → 改样式/移动 → 回读。
失败回滚：恢复成功或窗口已消失才 removeIfSame；否则保留条目，返回 RollbackFailed，留在内存表里等重试。
宿主窗口隐藏时，可见的 owned 窗口一并隐藏（各自一条日志），恢复时一并恢复。

## 4. 主程序
- 选项解析：未知参数 → 退出码 64。测试参数只在 `STAGEDECK_TEST_HOOKS` 构建里存在。
- 退出码：0 正常；2 已在运行；3 dry-run 发现残留日志；4 拒绝隐藏（缺白名单）；5 追踪器启动失败；6 看门狗未就绪；20 日志损坏（可救的已救）；21 有窗口恢复失败；64 参数错误；99 注入崩溃。
- 默认 dry-run 发现残留恢复日志时退出 3，窗口和恢复日志均不改动。用显式 `--recover` 或救援入口处理。已运行的 dry-run 通过托盘或救援也只提示。
- 正式隐藏模式启动时先恢复。只要有尚未恢复或无法核验的条目，或者日志无法打开、取得锁或读完，主进程继续运行，由 `canHide()` 统一禁止新隐藏。托盘可用时提示一次此次启动受阻的原因。
- 启动受阻时复用定时器检查完整日志。恢复成功、所属进程已结束、或句柄经 PID 与进程启动时间核对属于新进程后，可移除对应条目。确认没有启动残留且日志可用才解除限制，重试时间或次数不会解除限制。救援暂停和启动限制独立，任一成立就禁止隐藏。救援、恢复和切到已隐藏窗口时的恢复仍可执行。
- `--recover` 与 `--rescue`：走 executeRescue 后退出，不受 dry-run 影响。
- 启动恢复发现日志损坏（含归档失败）时，进入暂停一次，用户在托盘确认后才允许隐藏。确认不解除启动门槛，后续重试也不撤销确认。`--recover`、`--rescue` 的退出码 20 不变。损坏文件写回失败时不保留多余的归档副本。
- 隐藏前提：`--enable-hide` 且（`--allow-pid` 或 `--real-windows` 加至少一个 `--hwnd 0x…`）。allow-pid 记录启动时间并核对。
- `--no-watchdog` 与 `--enable-hide` 同用只允许测试构建。
- 看门狗就绪握手：创建 `WatchdogReady` 事件传给看门狗，等最多 3000 ms；没就绪 → 退出码 6 或（运行中）恢复全部并暂停、托盘提示。重启预算：60 秒内最多 5 次，超出则恢复全部并暂停。（A6 的测试会连杀 5 次，每次之间测试会等新看门狗就绪并换新的主进程，所以预算够用。）
- stop 事件名带主进程 PID 与启动时间，创建后 ResetEvent。正常退出时仍有启动残留、或无法确认日志可用，就保留待恢复条目并且不置 stop。运行中的恢复失败同样沿用原来的退出处理，未恢复时由看门狗接管。
- 未处理异常过滤器：只 TerminateProcess，由看门狗恢复。启动时 SetErrorMode(SEM_FAILCRITICALERRORS|SEM_NOGPFAULTERRORBOX)。
- WM_QUERYENDSESSION：恢复并暂停，返回 TRUE；WM_ENDSESSION TRUE 才停看门狗退出；FALSE 取消暂停。
- 追踪器回调只入队，主循环里 drain；遍历前复制 id。
- 切到已隐藏的窗口（前台事件）立即恢复，包括用户用 Alt+Tab、任务栏等主动切换。阶段 4 的一项例外经用户确认，实现和验收安排在阶段 4 第 3 步。
  - StageDeck 主线程在为自己发起的换台调用 `SetForegroundWindow` 前，登记待交接目标的 HWND、身份（PID、进程启动时间、线程 ID、类名）、当前事务号与 QPC 截止时间。有效期从登记起最多 1 秒。
  - 只对本次调用产生的预期前台事件延后恢复。调用成功、实际前台、目标身份和当前有效事务必须全匹配，且未到截止。用户切换、其他窗口、无法确定归属的事件仍走原来的立即恢复路径。
  - 动画正常交接时恢复目标。超时、事务取消、身份不符、出错时清除登记并立即走原恢复路径，仍校验身份，避免触碰复用句柄的新窗口。超时检查由主线程主动推进。
  - 例外只调节主线程处理前台事件的时机。写日志、看门狗、救援和主进程被强杀时的恢复按现有规则执行。

## 5. 看门狗
- 主进程异常退出：立即恢复；有 FailedLive 则每 1 秒重试，共 30 次，之后每 10 秒重试到 10 分钟。期间监听 `WatchdogTakeover` 事件，收到就让位退出。
- 热键、托盘、命令行三条救援走同一个 executeRescue；先发救援事件让主进程暂停，再恢复。
- 退出码：0 正常；2 已有实例；3 缺参数；4 窗口创建失败。

## 6. 测试构建与消息（仅 STAGEDECK_TEST_HOOKS）
- 产物：`StageDeckTest.exe` 配 `StageDeckWatchdogTest.exe`；正式版 `StageDeck.exe` 配 `StageDeckWatchdog.exe`。四个 exe 都输出到 `build/src/`。
- 主窗口类 `StageDeckMainWindow`，标题 `StageDeckMain[_tag]`；看门狗类 `StageDeckWatchdogWindow`，标题 `StageDeckWatchdog[_tag]`。窗口过程必须把 WM_NCCREATE 继续交给 DefWindowProcW，否则标题为空、FindWindow 找不到。
- 主窗口消息：WM_APP+12 隐藏全部允许的窗口；WM_APP+13 救援；WM_APP+14 循环（wp=次数，先全部隐藏再全部恢复算一次，返回完成次数）；WM_APP+15 查询（wp=键，返回值）：1 追踪数，2 隐藏数，3 dry-run 计划隐藏累计数，4 看门狗就绪，5 托盘图标已添加，6 已暂停，7 最近一次恢复失败数。
- 托盘：正式回调消息 `kMsgTrayIcon`（WM_APP+10），左键双击即救援，测试直接发这个消息。
- 看门狗消息：WM_APP+42 触发热键处理（未注册成功返回 0 且不处理，成功返回 1）；WM_APP+43 查询（1 = 热键已注册）。
- 测试参数（主程序）：`--hide-all-allowed`、`--test-shift-px N`、`--test-hang-after-hide-ms N`、`--crash-point after_journal|after_style|mid_restore`。`--hide-all-allowed` 时全部允许的窗口都隐藏，不看谁在前台；但切到已隐藏窗口仍会恢复它。
- 主程序通用参数：`--dry-run`（默认）`--enable-hide` `--allow-pid N` `--real-windows` `--hwnd 0x..` `--exclude-proc name.exe` `--rescue` `--recover` `--no-watchdog` `--no-tray` `--no-hotkey` `--hotkey STR` `--run-ms N` `--journal PATH` `--log PATH` `--watchdog-log PATH` `--instance-tag T` `--ready-event NAME`。`--ready-event` 在看门狗就绪、首次隐藏做完之后置位。
