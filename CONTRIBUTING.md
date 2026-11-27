# Contributing to StageDeck

感谢你对 **StageDeck** 感兴趣！提交代码或建议前，请先阅读以下工程规范与安全底线。

---

## 1. 不可破坏的安全契约（硬性要求）

所有涉及 `src/window/`、`src/watchdog/` 与 `src/app/` 的修改必须严格遵守 [docs/phase1_contract.md](./docs/phase1_contract.md)：

1. **写前落盘（Write-Before-Move）**：任何窗口隐藏或移出屏幕前，必须先将恢复记录原子写入 Recovery Journal；写盘失败必须中止隐藏。
2. **绝不误伤 ULW 窗口**：对使用 `UpdateLayeredWindow` 的窗口，禁止调用 `SetLayeredWindowAttributes`。
3. **无响应窗口隔离**：跨进程窗口操作必须经由 `SafeCalls` 超时包装，不得阻塞主 UI 线程或看门狗恢复流程。
4. **安全默认**：无 `--enable-hide` 时必须保持 `dryRun=true`；Release 构建中绝不包含 `STAGEDECK_TEST_HOOKS` 测试后门开关。
5. **测试隔离**：所有桌面自动化测试仅允许操作测试作业内创建的辅助窗口，严禁修改用户真实桌面窗口、开始菜单或开机自启项。

---

## 2. 编译与代码质量要求

- 使用 **MSVC C++20 + CMake + Ninja（Release）** 编译：
  ```powershell
  cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
  cmake --build build
  ```
- 全部目标在 `/W4 /permissive-` 下必须保持 **0 警告 / 0 错误**。
- `src/core/` 目录应尽量保持纯 C++20 逻辑（不引入重量级渲染/系统依赖），便于高频单元测试与跨帧率确定性验证。

---

## 3. 提交前必须通过的测试

提交 PR 前，请至少在本地确认以下测试全部通过（`FAIL=0`）：

```powershell
.\build\tests\StageDeckUnitTests.exe
.\build\tests\StageDeckPhase2LayoutTests.exe
.\build\tests\StageDeckPhase4PendingUnitTests.exe
.\build\tests\StageDeckPhase4FlightUnitTests.exe
.\build\tests\StageDeckPhase5DragUnitTests.exe
.\build\tests\StageDeckPhase6TopBarUnitTests.exe
.\build\tests\StageDeckPhase8UnitTests.exe
.\build\tests\StageDeckFullSpecUnitTests.exe
```

若改动涉及渲染、飞行动画、拖拽或顶栏行为，请额外运行四项隔离自检：
```powershell
.\build\tests\StageDeckPhase4FlightVerify.exe --self-check-isolated
.\build\tests\StageDeckPhase5DragVerify.exe --self-check-isolated
.\build\tests\StageDeckPhase6TopBarVerify.exe --self-check-isolated
.\build\tests\StageDeckPhase8Verify.exe --self-check-isolated
```
