# RustDesk 1.5.5-jiusi.1 · Windows x64

基于官方标签 `1.5.5`（`c8fcee54fa30`）。在 Windows 版的「设置 → 关于」查看发行版本。协议、Windows 数字版本和 `--version` 沿用官方版本。

## 在 Mac 会话里启用

连接 macOS 后，打开远程窗口的「键盘设置」，勾选「交换 Option 键和 Command 键」。需要键盘控制权限，并退出仅查看模式。此选项默认关闭，按远程设备保存，与「交换 Control 键和 Command 键」互斥。切换前请先松开修饰键。

| 本地操作 | 发往 Mac 的操作 |
| --- | --- |
| 左 Alt + C、V、Shift + Z | Command + C、V、Shift + Z |
| 左 Win + 左右方向键 | Option + 左右方向键 |
| 左 Alt + 单击 | Command + 单击 |
| Ctrl + C | Control + C |

右 Alt、右 Win 保留原映射。Windows 或本地快捷键工具可能先截获 Alt + Tab 和 Alt + Space。若远端没有收到，请先检查键盘输入源和本地拦截设置。

## 本机重建

在仓库根目录打开 PowerShell。以下命令使用本机已准备好的工具和桥接文件。

```powershell
. D:\code\tools\rustdesk-155-env.ps1
git submodule update --init --recursive
vcpkg install --triplet x64-windows-static --x-install-root="$env:VCPKG_ROOT\installed"
Push-Location flutter
flutter pub get --enforce-lockfile
flutter test --no-pub --concurrency=2 test
Pop-Location
cargo test --locked --release --lib --features hwcodec,vram,flutter
cargo test --locked --release -p clipboard
python .\build.py --portable --flutter --skip-portable-pack --hwcodec --vram
```

可运行目录为 `flutter\build\windows\x64\runner\Release`。运行时保留同目录 DLL 和 data。单文件打包使用 `libs/portable/generate.py`，按 [官方工作流](../.github/workflows/flutter-build.yml) 在打包前补齐虚拟显示、打印机和 WindowInjection 附件。请在打包副本中处理清单的 dpiAware 行，避免改动源码。

换机或清理缓存时需恢复以下构建输入。

- Rust 1.75.0 MSVC x64、LLVM 15.0.6，以及与 `vcpkg.json` 基线一致的 vcpkg。使用 x64-windows-static 作为主机和目标 triplet。
- Flutter 3.24.5，应用仓库的下拉菜单补丁，在 precache 后替换官方工作流校验过的 Windows x64 Release 引擎。Visual Studio 2026 需要在独立 SDK 的 `visual_studio.dart` 中将主版本 18 映射到 `Visual Studio 18 2026`。
- 从上游可信 CI 的 `bridge-artifact` 恢复 `src/bridge_generated{,.io}.rs` 和 `flutter/lib/generated_bridge{,.freezed}.dart`。本次使用上游提交 `0ecb288fd` 的产物 17064461913，SHA-256 为 `4adb4271fef75d995db1d8d6ba78c0ed226bb9583c45021ed78ce2feac9b0887`。该提交的 FFI 源码、桥接工作流、Flutter 锁文件与标签一致。升级时重新核对，避免复用不匹配的桥接文件。
