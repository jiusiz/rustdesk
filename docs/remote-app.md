# RemoteApp 本地开发版

Windows 和 macOS 均支持同平台和跨平台应用投射。应用在被控端当前登录的桌面中运行，无需部署 Windows 远程桌面服务。最多同时投射三个窗口，同一应用的多个文档可以分别选择。从设备列表进入「远程应用」不会打开远程桌面，也不会订阅或发送显示器画面。

## 从设备列表连接

1. 同平台连接时将主控端更新到此版本。被控端需支持独立远程应用协议，Windows 两端都更新后可正确区分 [Pause 和 Num Lock 的扫描码](https://learn.microsoft.com/en-us/windows/win32/inputdev/about-keyboard-input)。Mac 被控端需要 macOS 14 或更高版本，并为 RustDesk 开启屏幕录制和辅助功能权限。Windows 被控端需要系统支持按窗口采集，最低为 Windows 10 1903。保留键鼠控制权限并关闭仅查看模式。
2. 在设备列表中打开目标设备卡片的「⋮」菜单，选择「远程应用」。需要对方手动确认时，使用「请求批准 → 远程应用」。尚未记录系统类型的设备也能尝试连接，实际可用性在连接时确认。
3. 按原有方式完成密码验证、双重验证或等待授权。在网格顶部搜索应用名称或文档标题，双击或按 Enter 打开。「窗口」区按窗口显示，每个图标下方显示应用名和文档标题。「已安装」区显示没有可选窗口的应用，标有「运行中」的应用会尝试复用已有进程。按 F5 或点击刷新按钮更新目录，Mac 也可按 ⌘R。
4. 应用出现一个稳定的可投射窗口时自动打开。出现多个窗口时只列出这个应用的候选窗口，选择要投射的文档。已投射的窗口会回到前台。按 F5 返回完整列表。
5. 保留选择器，可继续打开其他窗口。要调回选择器，Windows 可在投射窗口标题栏点右键选择「Remote apps...」，Mac 可用标题栏的「•••」选择「搜索应用和窗口」。也可再次点击同一设备的「远程应用」。多个窗口共用这条连接。
6. 关闭单个投射窗口会停止对应的采集，保留被控端的原窗口。最后一个投射结束后，选择器会回到前台并刷新目录，可以在同一连接里再次打开应用。关闭独立选择器会结束全部投射并断开应用连接。对端撤权或网络中断仍会终止会话。

原有桌面工具栏的「应用」仍会在已打开的桌面连接中投射窗口，关闭该选择器只会隐藏它。要避免桌面流量，请直接从设备列表进入「远程应用」。如果同一设备另有一个普通桌面会话，该会话仍会继续传输自己的桌面画面。

## Windows 安装版的采集身份

Windows 将 WGC 使用的 CaptureService 列为[按用户运行的服务](https://learn.microsoft.com/en-us/windows/application-management/per-user-services-in-windows)。即使处于同一 Session，LocalSystem 调用 `GraphicsCaptureSession.IsSupported()` 也可能返回 `0x80070424`，而登录用户调用成功。这个错误码本身不包含服务名。

按[微软的交互式服务指引](https://learn.microsoft.com/en-us/windows/win32/services/interactive-services)和 RustDesk [终端助手](../src/server/terminal_helper.rs)的进程分工，安装版 `--server` 保留认证、权限检查和网络连接。它通过 `WTSQueryUserToken` 和 `CreateProcessAsUserW` 在自身所在会话启动登录用户的 `--remote-app-worker`，通过限制访问的本机命名管道通信。

- 服务启动时在后台探测 WGC，握手复用成功结果，失败后可重试。并发连接等待同一次探测，每次握手等待探测总计最多 5 秒。探测进程不会枚举窗口或采集画面。认证和键鼠权限检查通过后，首次请求目录时才启动该连接的助手，重新验证 WGC，再处理目录、启动、窗口采集、编码、应用声音和输入。断开连接后助手退出。
- 需要目标会话有已登录用户。没有可用的用户令牌或 WGC 不可用时，不回退到桌面。普通用户的输入受 Windows 完整性级别限制，高权限窗口和 UAC 安全桌面可能无法操作。
- 复测时在被控端服务日志中查看 `RemoteApp WGC probe`，确认助手为目标会话、`local_system=false`、`check=0x00000000`、`supported=1`、`available=true`。服务应记录 `supports_remote_app_only=true`，打开目录时应出现 `RemoteApp user worker ready`。最后确认能打开并操作普通窗口，单看探测成功无法确认出图。

## 应用声音

从设备列表连接时，主控端按设备的声音设置决定是否申请应用音频，仍需被控端允许音频。只给已投射的应用分配音频流。一个进程的多个窗口共用一条，同一连接中的不同进程按各自窗口编号传送。焦点切换保留声音，关闭最后一个相关窗口、撤销音频权限或断开连接会停止该路采集。通过已有桌面工具栏打开窗口时，桌面原有音频设置继续生效，不再叠加应用声音。

| 被控端 | 采集范围 | 限制 |
|---|---|---|
| macOS | [ScreenCaptureKit 的单窗口过滤器](https://developer.apple.com/videos/play/wwdc2022/10155/)按所属应用采音。macOS 14.2 起，若 1.5 秒后仍未收到样本且窗口进程正在输出声音，可尝试 [Core Audio 进程 Tap](https://developer.apple.com/documentation/coreaudio/capturing-system-audio-with-core-audio-taps) | 首次使用进程 Tap 可能需要系统音频录制授权。Tap 只选择窗口进程，独立音频辅助进程可能无声 |
| Windows | [WASAPI 进程回环](https://learn.microsoft.com/en-us/samples/microsoft/windows-classic-samples/applicationloopbackaudio-sample/)只包含目标进程及其子进程 | 需要 Windows build 20348 或更高版本。应用把播放委托给无关进程时可能无声 |

Mac 在所选窗口的[同一条 SCStream 上添加音频输出](https://developer.apple.com/documentation/screencapturekit/capturing-screen-content-in-macos)。关闭应用声音时会移除音频输出，保留窗口视频。实测从同一个终端直接执行两个应用的二进制程序时，两路采集可能都含有两个程序的声音。为避免这种串音，只有具备应用标识、父进程为 launchd 且自身为进程组组长的窗口进程才启用音频。该检查是保守筛选，无法证明所有第三方应用的音频路由都独立。通常可通过 Finder 或远程应用列表启动应用。

同一应用的其他文档或标签页可能一同发声。无法授权、设备不支持或采集失败时保持静音。独立会话不会改用默认音频输出的混音或麦克风。采集端按 48 kHz 双声道、每帧 10 毫秒送至现有 Opus 编码器，主控端按流使用原有音频解码和播放线程。发送端只保留有限的音频缓冲，出队时再次检查权限并丢弃超过 200 毫秒的旧包。

## 应用启动范围

- Windows 扫描当前用户和公共开始菜单的 Programs 目录。仅接受指向本地固定盘普通 EXE、无需参数及提升权限的快捷方式。刷新时生成新标识。启动前复查卷和文件标识，已有匹配窗口则直接列出。只允许以未提权的登录用户身份启动新进程。仅打包应用、脚本、带参数的入口及跳转到另一进程的启动器可能无法自动投射，仍可从窗口列表选择已运行的普通窗口。

- Mac 只在当前登录用户的图形会话中提供启动功能。查找 `/Applications`、`/System/Applications`、`~/Applications` 下最多四层的常规 GUI 应用包，最多返回 512 项。隐藏项、后台服务、菜单栏代理、链接到其他位置的应用、应用包内的辅助程序和 RustDesk 自身不列入启动目录。自定义目录、外接盘或缺少标准包信息的应用可先在 Mac 上打开，再选择「窗口」。
- 只有已认证、有键鼠控制权限的独立应用会话可以请求目录和启动应用。目录含名称、图标、运行状态和随机标识。刷新会使旧标识失效。启动时 Mac 重新校验应用包和可执行文件的文件标识，通过 NSWorkspace 打开。主控端不能指定可执行路径、命令行参数或要打开的文件。
- 应用会实际出现在 Mac 当前桌面，可能恢复上次打开的文档。首次启动、系统授权或登录提示可能需要在 Mac 上处理。如果应用只有一个窗口且已最小化，Mac 会尝试恢复它。按 Esc 清空搜索并取消尚未完成的启动等待，保留选择器。取消或关闭投射不会退出已经启动的应用。
- 每次等待一个应用，最长 60 秒。按返回进程的 PID、应用标识和 ScreenCaptureKit 窗口信息筛选。候选窗口稳定至少 0.8 秒才返回，其中任一窗口缺少标题时延长到 2.5 秒。持续更久的启动页仍可能被选中，进程切换、应用没有普通窗口或仅有系统对话框时可能无法自动投射。此时可重新进入选择器或按 F5 选窗，不会回退到桌面。
- P7 与 P8 混用时，仅提供已打开的窗口。旧端不支持独立应用会话时仍会拒绝连接。

## 权限与设置

- 两种入口共用 RustDesk 认证和设备权限。独立模式允许窗口控制、连接维护、已获授权的应用声音和普通剪贴板同步。不会订阅整机音频、文件剪贴板和显示器服务。关闭剪贴板同步可避免传送剪贴板内容。
- 授权后可以看到可选窗口的应用名和窗口标题。激活投射窗口或点击时可能改变被控端的焦点和指针，系统快捷键也可能影响其他应用。此模式不提供应用白名单或独立的安全桌面。
- 连接时沿用 RustDesk 的画质和自定义帧率。请求列表时读取设备的编码偏好和真彩设置，并按两端实际能力为新建窗口协商编码。改动画质或编码设置后，重新连接可应用到所有窗口。
- 默认使用 4:2:0。只有设备已开启真彩（`i444=Y`）、协商结果为 VP9 或 AV1 且解码器支持时才启用 4:4:4。选择自动编码且硬件 H.265 优先时，打开真彩也可能继续使用 4:2:0。
- 按键映射遵循 [RustDesk 原版的物理键映射](https://github.com/rustdesk/rustdesk/blob/15624fb6f84f6edd4fc4b2e45f3ef13e168c4383/src/keyboard.rs#L1399-L1434)。Windows 控制 Windows 时保留扫描码和 E0 扩展标记，Mac 控制 Mac 时保留系统虚拟键码，包括 A 键的键码 0。同平台连接隐藏跨平台交换选项，保留已保存的跨平台设置和翻译模式。
- Windows 主控端在标题栏右键菜单中切换翻译模式。控制 Mac 时还可交换 Option 与 Command、Ctrl 与 Command，沿用设备的键盘设置和互斥规则。翻译模式传输 Windows 已提交的 Unicode 文本，带控制键的快捷键仍使用映射。滚轮沿用反向滚动设置。
- 首次激活投射或切换投射窗口时，Mac 会尝试激活并抬起对应文档。此后 Mac 前台切换到其他进程，原应用仍保留准确的文档焦点时，键盘可以定向送达。若在 Mac 上切到同应用的另一份文档，校验失败的按键会被丢弃。点击原投射窗口可尝试重新获得焦点。

- Mac 主控端在「•••」中切换翻译模式，控制 Windows 时还可交换 Ctrl 与 Command。翻译模式通过 [NSTextInputClient](https://developer.apple.com/documentation/appkit/nstextinputclient) 发送输入法确认的文本。Command + W 关闭本地投射。Windows 被控端校验前台窗口及鼠标落点后调用 [SendInput](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-sendinput)。[系统限制前台切换](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setforegroundwindow)或目标完整性级别更高时，部分输入会失败。

## 本机预览

在仓库根目录执行以下命令。预览工具只展示已打开窗口的采集效果，不包含主控端的启动选择器和音频播放。它复用被控端的原生采集代码，使用本机权限，不连接服务器。它会列出可选窗口，选择后激活原窗口。在原窗口上操作，观察预览中的文字、遮挡、菜单和弹窗。预览的可见范围受面板边界限制。

```sh
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
xcrun --sdk macosx clang++ -std=c++17 -fobjc-arc -mmacosx-version-min=14.0 \
  examples/remote_app_preview.mm -framework AppKit -framework CoreMedia -framework CoreAudio \
  -framework ScreenCaptureKit -framework CoreVideo -framework ApplicationServices \
  -o "$TMPDIR/RemoteAppPreview"
"$TMPDIR/RemoteAppPreview"
```

macOS 14.4 及以上可运行下列原生回归测试。它创建两个部分重叠的纯色窗口，检查主视频与浮层截图是否各自保留原图，并验证改标题后仍能区分可点击区域与遮挡区域。测试只查询鼠标落点，不发送点击。

```sh
xcrun --sdk macosx clang++ -std=c++17 -fobjc-arc -mmacosx-version-min=14.4 \
  examples/remote_app_macos_test.mm -framework AppKit -framework QuartzCore -framework CoreAudio \
  -framework ScreenCaptureKit -framework CoreMedia -framework CoreVideo -framework ApplicationServices \
  -o "$TMPDIR/RemoteAppTest" && "$TMPDIR/RemoteAppTest"
```

通过 RemoteApp 验收输入时，在 VS Code 中交替点击两个文件标签，让窗口标题连续变化。再在编辑区右击，点选「命令面板」，按 Esc 后立即切换文件。菜单打开时主画面应保持原尺寸，菜单里不应出现缩小的编辑器。关闭菜单后第一次左击就应切换文件。

## 构建与回归

macOS ARM64 依照本分支的 Flutter 工作流，在构建副本中应用 Flutter 3.44 补丁和 macOS 12.3 部署目标，使用匹配的桥接文件。Xcode 27 需要把相同的部署目标传给 Pods。旧系统仍可使用原有桌面功能。独立应用连接遇到旧客户端或不支持的系统会提示不可用并断开。

```sh
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
export MACOSX_DEPLOYMENT_TARGET=12.3
export FLUTTER_XCODE_MACOSX_DEPLOYMENT_TARGET=12.3
cargo test --locked --lib --features flutter,hwcodec,unix-file-copy-paste,screencapturekit -- remote_app session_scope login_method closing_last_desktop_window video_qos
(cd flutter && flutter test --no-pub test/remote_app_test.dart test/peer_card_menu_semantics_test.dart)
python3 build.py --flutter --hwcodec --unix-file-copy-paste --screencapturekit
```

Windows x64 的依赖及客户端构建见 [Windows 构建说明](windows-x64-jiusi.md)。新增 protobuf 消息由 Cargo 在构建时生成。无需新增 Flutter Rust Bridge 接口。可在 Windows 运行以下测试。

```powershell
cargo test --locked --lib --features flutter,hwcodec,vram -- remote_app session_scope login_method closing_last_desktop_window video_qos
```

## 数据和输入路径

- 主控端通过当前桥接接口向 Rust 传递独立连接意图，启动前读回确认。复用既有连接协商和认证。只有被控端在登录挑战中声明 `Hash.supports_remote_app_only`，主控端才会发送 `LoginRequest.remote_app_only`。不支持时终止，防止旧端忽略未知字段后按普通桌面处理。
- 被控端把会话类型绑定到首次登录，认证成功后用 `PeerInfo.remote_app_only` 确认，显示器列表为空。主控端检查本地原生窗口支持、对端声明的 `remote_app=1`、会话类型、显示器列表和键鼠权限，再自动请求应用列表。普通桌面帧到达时直接断开。
- 被控端不会进入显示器枚举和桌面订阅流程。独立会话拒绝切换或采集显示器、桌面输入、截图等命令。视频队列仅允许窗口消息，普通消息队列也丢弃桌面视频帧、整机音频帧及其格式消息。
- 消息使用 libs/base/protos/message.proto 中的 RemoteApp，复用当前加密连接。窗口编号与显示器编号独立。每个连接最多三个主窗口，每个主窗口最多六个浮层。
- Windows 使用 [CreateForWindow](https://learn.microsoft.com/en-us/windows/win32/api/windows.graphics.capture.interop/nf-windows-graphics-capture-interop-igraphicscaptureiteminterop-createforwindow) 和 [CreateFreeThreaded](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.direct3d11captureframepool.createfreethreaded) 为选定窗口采集 D3D11 帧。取最新帧，尺寸变化后重建帧池。通过窗口所有者和菜单线程归属筛选附属窗口。D3D11 暂存纹理读回内存后交给原版内存输入编码路径，尚有 GPU 到 CPU 的复制。Mac 主控端以 NSWindow 和附属 NSPanel 承载窗口与浮层，按窗口逻辑尺寸和实际像素等比排布。
- Mac 只用 ScreenCaptureKit 的独立窗口过滤器。按 [pointPixelScale](https://developer.apple.com/documentation/screencapturekit/sccontentfilter/pointpixelscale) 采集 Retina 像素，主窗口最多 9,437,184 像素，单边最多 8192，超限按比例缩小并向下取偶数。浮层最多 2,097,152 像素。启动或更改尺寸后 200 毫秒仍无帧时允许同窗口截图补帧，超过一秒仍缺首帧时每个窗口至多重建一次流。稳定出帧后，若新输入未引起画面更新则按需探测，丢弃迟到和重复截图。静止窗口不会因为鼠标移动而重建采集流。在连续两次截图相同时，非活动窗口的补帧间隔放宽到 1 秒，活动窗口空闲时放宽到 400 毫秒。正常视频帧不经过这个限速。打开菜单时优先安排浮层截图，保留对主窗口内自绘菜单的探测。对端报告解码失败后也可对静止窗口请求一次新图。
- 主控端在 List 中附带当前 `scrap::Decoder` 可用的 `SupportedDecoding`。被控端复用 `scrap::Encoder` 的偏好和能力选择、`video_service` 的内存输入配置、像素转换和编码实现。每个窗口独立创建编码器和解码器。支持 VP8、VP9、AV1 及双方可用的 H.264、H.265。无对端能力时使用 VP9 4:2:0。硬件编码创建失败或主控端请求回退时，该窗口改用 VP9 4:2:0。应用流不参与普通桌面的全局编码投票。
- Windows 复用 RustDesk 的硬件配置加载和内存输出解码器。Win32 原生窗口接收 BGRA 并交给 Direct2D，未启用 Flutter 显存纹理解码链路。能协商到 H.264/H.265 本身不能证明 Windows 已使用硬件解码。
- 每条应用连接有独立的 `VideoQoS`，使用原版的图像质量、定制帧率、延迟回包以及超时反馈。主流采集上限 60 FPS，非活动窗口上限约 12.5 FPS。沿用普通原生桌面的节奏，连接从视频队列取走一帧即可继续编码。每个表面最多一帧正在编码或等待本地出队，采集期间覆盖未编码样本。桌面的 `video_ack_required` 不控制应用流。旧被控端没有 `local_pacing` 时主控端继续回 ACK。参考原版 Quartz 采集和视频服务，相同像素跳过重复转换与编码，允许有延迟的编码器重复输入最多 10 帧以排空输出。改尺寸或切换编码器后强制重新编码。
- Mac 通过辅助功能菜单与窗口通知触发重新枚举，同时保留轮询。按进程、窗口关系和命中范围核实菜单、子菜单和表单归属。macOS 14.2 起，主视频和单窗口截图均关闭 [includeChildWindows](https://developer.apple.com/documentation/screencapturekit/scstreamconfiguration/includechildwindows)，避免菜单伸出窗口时整组画面被缩小并重复采集。独立浮层使用带透明通道的 BGRA 和 Zstd，不重复发送相同画面。Windows 用附属分层窗口显示浮层，主窗口移动或缩放时重新定位。
- 主窗口传输逻辑点、标题和实际像素宽高。Windows 独立窗口线程请求[每显示器 DPI 感知](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setthreaddpiawarenesscontext)，用 [GetDpiForWindow](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getdpiforwindow) 将点换算成客户区像素，按工作区限制初始大小。跨屏时遵循 [WM_DPICHANGED](https://learn.microsoft.com/en-us/windows/win32/hidpi/wm-dpichanged)。主动拖动边框结束、最大化或还原时才发送调整请求，Mac 校验后通过辅助功能修改可写的窗口尺寸。受限窗口以 Mac 实际大小为准，Windows 保持宽高比。
- Windows 用有效画面区域映射坐标，去掉黑边。Mac 键盘输入核实进程、标题、几何位置和文档焦点后，使用 [CGEvent.postToPid](https://developer.apple.com/documentation/coregraphics/cgevent/posttopid%28_%3A%29) 定向投递。
- Mac 鼠标移动、按下和滚动使用 [AppKit 命中测试](https://developer.apple.com/documentation/appkit/nswindow/windownumber%28at%3Abelowwindowwithwindownumber%3A%29)核对具体窗口编号，标题变化和控件层级不会阻止已命中的点击。按下和抬起沿用 [RustDesk 的 HID 事件路径](https://github.com/rustdesk/rustdesk/blob/15624fb6f84f6edd4fc4b2e45f3ef13e168c4383/libs/enigo/src/macos/macos_impl.rs#L147-L170)。若新弹出的菜单遮住落点，或投射失焦、关闭，RemoteApp 会在最后确认的位置释放已按下的鼠标键。

## 故障恢复

- 参考原版[视频接收队列](../src/client/io_loop.rs)和[视频服务](../src/server/video_service.rs)，独立处理每个窗口。解码器暂时没有输出时保留上一次画面。队列积压时丢弃过期音频，视频出现缺口后跳过依赖缺失帧的后续画面，队列排空后为受影响的窗口请求关键帧。浮层解压、绘制失败只移除该浮层。
- 主控端通过 `Ack(false)` 和 `refresh=true` 请求按当前编码重新生成关键帧。被控端复用最近的窗口图像或重新截取该窗口，绕过静止画面去重，并在新帧上标记 `refresh=true`。只有这张新帧仍解码失败，主控端才发原有的回退请求。旧版被控端会忽略新标志，按原有规则处理回退。升级双方后才能完整使用此恢复流程。
- 编码器出现错误时，已经正常工作过的编码器优先用原配置重建，再根据需要回退至 VP9 4:2:0。没有产出数据包的帧由本地释放队列位置。单次采集或编码失败不会关闭整个会话。窗口已关闭、采集权限撤销、采集流确认终止时，结束对应的投射。
- 输入拥塞时允许舍弃鼠标移动样本，按下和释放仍按顺序交付。Windows 服务将本地出队通知和权限变更与远端输入分开排队。键鼠撤权、退出和真正的连接中断仍然终止相应控制。
- 刷新目录失败不关闭现有投射。快速重复刷新会合并，最后一次请求仍会得到处理。独立会话的采集助手退出后，选择器保留已认证的连接，按 F5 可以重新请求目录。

## 已知限制与后续验收

当前属于开发版。还需在实际 Windows 和 Mac 之间验证多屏与 DPI、窗口拖动、系统保留快捷键、切换仅查看、断线重连、弱网和长时间运行。不能用本机回环数据替代 Windows 屏幕呈现时延。

菜单打开仍可能超过 100 毫秒目标。连续右击若遇到系统菜单关闭动画，下一次弹出会延后。录屏服务资源不足时，同窗口截图可以保持画面可见，帧率会降低，声音也可能中断。浮层依赖目标应用的辅助功能信息，第三方自绘弹窗、跨进程输入法候选框、独立文件选择器和复杂多文档场景需要逐项验证。不能确认归属时会漏显。点击主窗口时，Mac 可尝试将它抬到前面，落点仍被其他窗口遮挡时会拒绝按下。Mac 应用可能忽略后台按键，或要求先激活文档才能显示菜单和表单。Windows 原生系统菜单或拖动期间，消息循环可能暂时阻塞绘制。恢复后可能需要等待新的关键帧。

## 本地验证记录

以下结果来自 Apple Silicon 上的开发副本。输入只发往隔离的测试文档和自建的 AppKit 窗口。加密 TCP 回环使用独立配置、一次性密码和直接设置的回环密钥，走实际登录与被控端消息处理流程，未经过公网、连接中继或 Windows 界面。

### 同平台连接

| 验证 | 本机结果 |
|---|---|
| Mac 控制 Mac | 加密回环使用客户端登录处理生成的首个目录请求。两个测试应用冷启动，三个窗口分别解码。关闭最后一个投射后用原连接重开，撤销控制权限后停止投射。全程没有桌面帧、整机音频或显示器订阅 |
| AppKit 窗口 | A 键、右 Command、左右 Shift、Ctrl 点击、中文和表情输入、双倍像素与子窗口检查通过。同平台隐藏交换菜单后，翻译模式仍触发正确的命令 |
| Windows 控制 Windows | 两个原生模块通过 Windows x64 交叉编译和链接。在 Mac 开发副本中单独运行 Windows 键盘映射分支，并检查 Pause、Num Lock 和 E0 扩展键的输入结构。未运行 Windows 系统或验证实际按键注入 |
| 回归 | Rust 48 项、Flutter 41 项通过。覆盖设备卡片入口、独立会话、同平台按键和跨平台交换设置。未做两台设备之间的实机测试 |

### P13 应用网格、重复投射和窗口圆角

| 验证 | 本机结果 |
|---|---|
| 原生选择器 | 在 AppKit 测试窗口中用 4 个窗口、26 个应用检查默认六列和窄窗口。双击文档、双击应用、按标题搜索并回车、Esc、F5、关闭投射后重新打开、关闭选择器均产生预期事件 |
| 加密 TCP 回环 | 关闭唯一投射后，在同一登录连接中重新请求目录，再打开同一窗口并解码。两次回环分别覆盖旧目录和新版网格、冷启动和多文档，均未收到桌面视频或整机音频 |
| 图标 | 新版发起方在独立应用目录请求中设置 `grid_catalog`。通过同一目录内的随机标识关联窗口与应用，未传递应用路径。129 个应用的 48 × 48 BGRA 图标从 1,188,864 字节压缩到 495,112 字节。旧版仍收到 24 × 24 图标，旧版 Mac 返回的窗口按运行中的同名应用尝试匹配 |
| 圆角 | Mac 保留 ScreenCaptureKit 的透明边缘。主画面编码前，对四角 64 像素范围内贴边的透明和半透明部分，按行延展最近的不透明颜色。三个测试窗口解码后的左右下角均保持对应的底色。菜单和浮层保留透明通道。此方法填平白角，投射区域仍为矩形 |
| Windows | 两个 x64 原生模块通过 MinGW-w64 编译和链接。本机单独运行网格布局计算，在 100%、125%、150%、175%、200%、250%、300% 缩放下检查四种宽度、滚动定位和鼠标命中。未运行完整 Windows 客户端，实际字体、输入法、多屏缩放和圆角外观仍需实机复核 |
| 回归 | 46 项 Rust 测试、40 项 Flutter 测试通过，8 种编解码设置各解码 6/6 帧 |

### P12 对照 Mac 原生菜单和输入

在同一台 Mac 上用同一个 AppKit 测试程序、三个重叠文档和同一份 NSMenu 做两组各 20 轮测试。本机组直接投递系统鼠标事件，RemoteApp 组同时采集三个窗口并通过被控端输入接口右击与点选。两组均执行了 20 次菜单命令。下表为中位耗时。

| 测量区间 | 本机直接操作 | RemoteApp 被控端 |
|---|---:|---:|
| 右击到系统窗口列表出现菜单 | 41.7 ms | 25.9 ms |
| 系统列出菜单到采集取得菜单像素 | 无采集 | 80.4 ms |
| 右击到采集取得菜单像素 | 无采集 | 108.9 ms |
| 点选到本地采集不再列出浮层 | 无采集 | 4.1 ms |
| 点选到系统窗口列表移除菜单 | 342.7 ms | 352.1 ms |
| 点选到应用执行命令 | 364.8 ms | 363.4 ms |

窗口列表只反映 WindowServer 的可见状态。各行独立统计，不能相加，也不能据此比较两端屏幕的实际显示时间。采集时间止于被控端取得首批像素，未包含压缩、传输和主控显示。点选后约 360 ms 才执行命令的现象在本机同样存在，保留系统菜单生命周期。打开阶段减少了同一动画内的辅助功能通知引起的重复枚举。调整前 15 轮从右击到取得像素的中位数为 122.4 ms，调整后仍有超过 100 ms 的情况。

| 本机验证 | 结果 |
|---|---|
| 快速重复右击 | 桌面 ACK 标志开启，未回应用正向 ACK。上次浮层移除 150 ms 后再次右击，12/12 轮打开和点选成功，含等待原生菜单关闭在内的打开中位耗时 349 ms |
| Mac 主控 | 按住 Shift 切出投射窗口，回来后松开，不产生额外按下。左右 Shift 可分别按下和松开。按住 Ctrl 再点击时先发修饰键。首帧前和黑边上的点击被忽略，画面内点击正常。双倍像素、附属面板、输入法提交通过 |
| Command 快捷键 | 向测试程序自身投递系统键盘事件。原先 Command + C 缺少 C 的抬起。修复后先松字母、先松 Command、持续按住 Command 连按 C 和 V、单独按 C，合计 16 个按下和抬起事件顺序正确，无残留按键 |
| Mac 被控 | 用 NSTextView 核对翻译模式的英文、中文、表情以及连续 250 个汉字，失焦后拒绝按键和文本，重新激活后 Command + A 全选替换成功。窗口从 440 × 302 调到 590 × 390，画面和几何信息同步更新 |
| 窗口生命周期 | 最小化后连接保留，恢复后画面继续更新。NSWindow 实际销毁后投射结束。应用仅隐藏或保留窗口对象时，系统仍可能列出该窗口，投射可能停留，需要在主控端关闭 |
| 浮层和采集 | 二级菜单点选和附属表单确认后均没有残留浮层，三个重叠窗口颜色正确。动态窗口首帧 77 ms，5 秒内取得 257 个连续流样本，没有重建。20 轮创建、出帧和销毁后，录屏服务每轮均为 98 个文件描述符，其中 90 个管道 |
| 独立连接 | 两次加密 TCP 回环覆盖冷启动、取消、复用、多文档选择、三窗口解码、撤权和断开。均为 0 个显示器、0 帧桌面视频、0 包整机音频。未申请应用声音时为 0 包应用音频 |
| 应用声音 | 两个独立应用分别播放 600 Hz 和 1300 Hz。回环解码各 549、100 个音频块，两路均以自己的频率为主，收到撤权通知后无后续声音。另测单独停用第一路的 1.1 秒内分别收到 0、110 个音频块，恢复后分别为 102、110 个 |
| 构建与回归 | 44 项 Rust 测试和 40 项 Flutter 测试通过。8 组编码与变尺寸各解码 6/6 帧，自动选择 H.265 硬编，VP9 和 AV1 分别验证默认 4:2:0 与开启真彩的 4:4:4。Windows x64 两个原生模块通过 MinGW-w64 交叉编译和链接，尚未验证完整 Windows 客户端 |

### P11 连续采集、应用声音和菜单

在 macOS 27.2.1 ARM64 上，独立的原生采集程序同样出现启动成功、回调为零。录屏服务 `replayd` 的日志出现 `Unable to create FigRemoteQueueSender err=24`，当时打开了 254 个文件描述符，其中 246 个是管道，系统默认软限制为 256。经授权重启一次当前用户的录屏服务，相同测试程序在 5 秒内从 0 帧恢复到 236 帧。服务最初耗尽资源的原因仍未确定。客户端不会自行重启系统服务。

| 验证 | 本机结果 |
|---|---|
| 动态窗口 | 最终版首帧 88 毫秒，5 秒从 SCStream 取得 244 帧，未重建流。测试窗口每 50 毫秒变色，采集帧数包括重复内容。另一组以约 16 毫秒间隔重绘，1060 × 652 窗口在 5 秒内取得 281 帧，1200 × 752 窗口取得 273 帧，均不代表远端显示帧率 |
| 资源释放 | 部分早期短命测试进程退出后仍有管道存留。最终版连续创建、出帧、销毁 20 次，服务每轮结束均为 98 个文件描述符，其中 90 个为管道。未覆盖进程崩溃或强制退出 |
| 未请求声音 | 加密 TCP 回环下三路窗口分别解码 32、1、1 帧，应用音频包为 0。两组回环均拦截 6 次桌面探测，桌面视频、整机音频、显示器服务均为 0 |
| 请求声音 | 两个临时应用分别循环播放 600 Hz 和 1300 Hz 的低音量信号。冷启动、三窗口加密 TCP 回环与 Opus 解码后，两路分别获得 560 和 100 个音频包，目标频率分量均超过另一频率分量的 1000 倍。第三个窗口属于第二个应用，无重复音频。收到撤权消息后未再收到声音。未测 Windows 扬声器实听 |
| 音频开关 | 单独停用第一路后，1.1 秒内两路分别读到 0 和 110 个音频块，恢复后分别读到 102 和 110 个，视频持续更新。直接从同一终端启动的两个测试进程均为 0 个音频块。Core Audio Tap 仅做数据处理测试 |
| 应用自行弹出菜单 | 从测试程序发起弹出到取得菜单像素，20/20 成功，中位数 114 毫秒，P95 为 138 毫秒。每轮开始后 1.5 秒检查，未发现残留浮层 |
| 右击与点选 | 每次间隔 650 毫秒的 20 轮原生右击，中位打开时间 133 毫秒，P95 为 147 毫秒，点选到移除中位数 5 毫秒。二级菜单和附属表单通过 |
| 快速重复右击 | Rust 主机测试中启用桌面 ACK 标志，未发送应用正向 ACK。距上次移除 150 毫秒再右击，12/12 次打开和点击均成功，打开中位数 358 毫秒，点选到收到移除消息中位数 5 毫秒。包含等待前一次菜单动画结束的时间 |
| 回归 | Rust 44 项、Flutter 40 项通过，8 组编解码与变尺寸各解码 6/6 帧。Mac 主控原生界面检查通过。Windows x64 原生模块通过 MinGW-w64 编译和链接，未构建完整 Windows 客户端，未做 Windows 实机验证 |

以上菜单数据不含跨设备网络与主控端显示耗时。以下保留历史版本结果。

### P10 双向应用与音频

| 检查 | macOS ARM64 本地结果 |
|---|---|
| Rust、Flutter 与原生接口 | Rust 43 项、Flutter 40 项通过。Flutter 定向分析仅报告 8 条既有提示。两个平台的原生模块各有 36 个应用接口符号，与 Rust 声明的名称一致。Windows 的采集和主控模块通过 MinGW-w64 x64 编译及链接，未做 MSVC、完整 Windows 客户端或实机验证 |
| Mac 主控 | AppKit 选择器按名称筛选，启动标识、原生主窗口、双倍像素画面、附属面板定位、中文与表情文本、带 Shift 的右击和关闭通过。测试直接调用原生界面，输入与画面来自本地测试数据 |
| 独立连接 | 加密 TCP 回环启动两款临时应用，测试刷新后失效标识、等待取消、已有窗口复用、多文档选择与三路视频解码。登录返回 0 个显示器。两条队列的桌面视频和整机音频探测、两次显示器请求均被拦截。未申请应用声音时收到 0 个应用音频包。撤销键鼠权限后无新应用消息 |
| 编解码 | 8 组编码、色度及动态尺寸测试均解码 6/6 帧。自动、指定 H.264 和指定 H.265 在本机均协商为 H.265 硬编。VP8、VP9、AV1 以及显式开启的 VP9 和 AV1 真彩通过 |
| 声音 | 两种立体声采样布局通过 CMSampleBuffer 和进程 Tap 数据处理测试，Opus 按流往返、源去重和窗口切换通过。用独立进程生成 600 Hz、1300 Hz 测试音时，ScreenCaptureKit 没有交付音频样本。Core Audio 测试等待系统音频权限时已停止，未确认双应用实录隔离、播放及撤权时延 |
| Mac 无帧 | 动态测试窗中 SCStream 启动并重建后仍交付 0 个有效帧。最终版本从同一窗口补到首帧耗时 284 毫秒，5 秒得到 28 帧，中心像素有 27 种不同值。系统连续回调缺失原因未确认 |
| 菜单采集 | 最终版本中，测试应用自行打开同一菜单 20 次，均取得菜单像素。从应用发起弹出到原生采集取得首帧，中位数 416 毫秒，P95 为 590 毫秒。菜单由应用自行取消时，9 轮在弹出后 1.5 秒仍可枚举到浮层。当前结果未达到 100 毫秒目标 |
| 菜单输入 | 调整静止窗口补帧间隔之前，连续 12 轮右击、点选和移除均完成，点选到收到移除消息为 2–12 毫秒。二级菜单、附属表单和三重叠窗口取色通过。随后复测时，系统报告点击位置归属其他进程，投递被拒绝。最终版的自主弹出测试只验证采集，不验证点击 |

这些时延均在单机测得，包含系统调度、原生动画和本机采集的影响。点击可用菜单叶项时，主控端可先收起浮层，若操作被取消则重新取图。关闭动画期间，仅暂存同一焦点文档内按下与抬起位置、修饰键一致的下一次右击，失焦时清除，投递前重新检查命中。应用自行关闭、Esc 取消、子菜单和禁用项仍按原生窗口状态处理。以下历史版本的采样条件不同，不能直接比较绝对耗时。

### 历史验证

| P9 检查 | 本机结果 |
|---|---|
| 编码、色度和动态尺寸 | 8 种组合，每组 6 帧，覆盖 720 × 484 和 844 × 566。自动和 H.265 使用 hevc_videotoolbox 硬件编码。本机未探测到 H.264 硬件编码器，指定 H.264 时协商为 H.265。VP8、VP9、AV1 的 4:2:0 和显式开启的 VP9、AV1 4:4:4 均解码并校验颜色与尺寸 |
| 无逐帧远端 ACK | 三个窗口在不发正向 ACK 时均解码成功。非活动按键、失焦和失效浮层点击未中断投射。四次桌面探测均被拦截，桌面帧和显示器服务均为 0，撤销权限后没有新的应用消息 |
| 主控端 | 用模拟 Win32 事件和绘制回调运行 Rust 控制器，走通临时 AppKit 应用启动、复用、手动选择和三窗口解码，接收 360 × 242 点几何信息，观察到 AV1。x64 原生 C++ 模块用 MinGW-w64 交叉编译并链接 |
| 解码回退 | 三路 AV1 回环中将第三路首帧替换为空帧，主控端发出一次回退请求。只有该窗口切换至 VP9，另外两路继续使用 AV1，最终三路中心取色均正确 |
| 连续右键 | 自建 AppKit 菜单打开、选择、关闭 100 次均成功。发起右击到浮层解码中位数 181 ms，P95 为 224 ms。选择子项到收到移除消息中位数 414 ms，P95 为 457 ms。该项走本机采集、编码和解码，模拟发送队列取帧，无真实网络和 Windows 显示耗时 |
| 缩放计算 | 直接提取 Win32 模块的尺寸、画面区域、指针和浮层计算，在本地用模拟的窗口和显示器数据运行。3 组窗口、1× 和 2× Mac 像素倍率、100% 至 300% 的 7 档 Windows 缩放共 42 种组合通过，含负坐标和工作区限幅。尚未验证真实系统的消息顺序和渲染效果 |
| 右键与子窗口 | 一轮实测中，从发完右键抬起到本机取得菜单像素，TextEdit 137 ms、Chrome 156 ms、VS Code 226 ms。各应用均可用 Escape 关闭。AppKit 二级菜单可悬停展开、选择子项，附属表单可用回车关闭。上述单次样本不含 Windows、网络及按下到抬起之前的时间 |
| 输入与尺寸 | TextEdit 在后台且保留文档焦点时收到物理键和中文，前台进程未变化。TextEdit 调整到 740 × 482 点，得到 1480 × 964 像素。Chrome 和 VS Code 调整到 1010 × 715 点，得到 2020 × 1430 像素 |
| 采集降级 | 连续跑原生测试时，旧版本和新版均出现 SCStream 启动成功但完全无样本。加入同窗口补帧后，三个重叠窗口均取得正确颜色，真实应用和菜单复测通过。触发原因尚未确定，降级时帧率有限 |
| 本地构建和单元测试 | 40 项 Rust 回归、39 项 Flutter 测试通过。在 Mac 临时开启 Windows 的 Rust 控制端路径，9 项相关测试通过，其中部分与前述测试重叠。未开启 hwcodec 的 Mac 编译检查也通过。启用 hwcodec 的 arm64 Release 已构建，打包解压后通过本地签名验证和版本检查 |

以下为历史基线，早期数据不用于说明 P9 当前性能。

| P8 检查 | 本机结果 |
|---|---|
| 未运行应用 | 两个临时 AppKit 应用均出现在目录中，带有图标。刷新后旧标识被拒绝。另一次原生测试替换了测试应用的可执行文件，旧条目无法启动。普通桌面会话不能取得启动目录或发起启动 |
| 冷启动与复用 | 单窗口应用先显示短暂启动页，切换到主窗口后自动投射。取消等待后重试可复用同一窗口。单独最小化测试窗口后再选应用，窗口恢复，编号不变。另一个应用只返回自己的两个文档窗口 |
| 主控端 | 在临时构建副本中启用 Windows 的 Rust 控制逻辑，用模拟 Win32 选择事件和绘制回调验证自动选窗、激活已有窗口、选择文档。三路 VP9 均解码并核对中心颜色 |
| 桌面隔离与撤权 | 登录返回 0 个显示器。两条发送队列的桌面帧和两次显示器请求均被拦截，桌面帧与显示器服务均为 0。撤权后请求启动与目录均未收到应用消息 |

| P7 检查 | 本机结果 |
|---|---|
| 连接和选窗 | 登录返回 0 个显示器，选择三个窗口后均解码成功，尺寸和中心取色正确 |
| 桌面画面隔离 | 向两个发送队列各放入一条模拟桌面帧，再请求切换和采集显示器。整个会话收到 0 个桌面帧，未创建显示器视频服务 |
| 右键与撤权 | 第三个窗口打开和关闭原生右键菜单。通过连接管理 IPC 撤销键鼠权限后再次请求列表，收到 0 条应用消息，断开后连接已移除 |
| 兼容性 | 登录前拒绝不支持的对端，禁止把独立应用登录改为桌面登录。同一设备的两种会话可分别关闭 |

P8 的本地回归中，16 项 Rust 测试和 39 项 Flutter 测试通过。P7 的已打开窗口、三路解码、菜单和撤权回环也已重跑。Flutter 通过替代桥接对象验证密码、二次验证、连接复用、关闭和旧版核心拦截。Windows 的 C++ 模块已用 MinGW-w64 交叉编译并链接，Windows 控制端 Rust 代码在 Mac 副本中单独开启检查。完整 Windows 客户端构建和双机交互待验证。

以下为早期窗口采集和编解码测试，菜单耗时不包含 Windows 呈现或实际网络延迟。

| 检查 | 本机结果 |
|---|---|
| 三个互相遮挡的 360 × 242 点窗口 | 分别取得 720 × 484 像素画面，中心取色与各自背景一致 |
| 轮流切换活动窗口 | 5 次按键送达目标，5 次非活动窗口输入被拒绝 |
| 右键菜单 | 100 次打开和关闭。点击到首张浮层解码的 P95 为 163 ms，点击到收到移除消息的 P95 为 405 ms |
| 二级菜单 | 悬停后识别到两层，选择子项后两层均移除 |
| 原生表单 | 键盘触发表单后取得浮层，按回车后移除 |
| 采集流反复打开和关闭 | 同一测试窗口 500 轮，每轮均取到首帧并关闭 |
| 三窗口动态文本 | 预热 2 秒，计时 10 秒，前台解码 496 帧，两个后台窗口各解码 121 帧 |
| Windows 本机交叉检查 | MinGW-w64 编译并链接 x64 原生窗口模块。控制端 Rust 逻辑在 Mac 构建副本里单独启用检查 |

Mac 的应用包在构建后还会复制 service。本机无签名证书时，需要在复制后重新做本地签名。下面的命令只适用于自己编译的开发包，会移除 Hardened Runtime 标记。发布时仍应使用原有正式签名和公证流程。

```sh
app=flutter/build/macos/Build/Products/Release/RustDesk.app
codesign --force --sign - --preserve-metadata=entitlements,identifier "$app"
codesign --verify --deep --strict "$app"
"$app/Contents/MacOS/RustDesk" --version
```

## 现有路径的改动范围

P13 在 RemoteApp 内调整以下路径。普通桌面连接、设备列表入口、权限、音频和编解码协商保持原样。

| 文件 | 现有路径与变更原因 |
|---|---|
| `libs/base/protos/message.proto` | 为独立目录增加可选网格能力、图标和窗口归属，旧端仍沿用原有字段 |
| `src/remote_app/applications.h`、`src/remote_app/windows_apps.h` | 按请求从各自系统读取相应尺寸的应用图标 |
| `src/remote_app/capture.mm`、`src/remote_app/capture_windows.cc` | 通过窗口所属的本地应用匹配目录项。Mac 还保留主窗口透明边缘以去掉白角 |
| `src/remote_app/host.rs` | 压缩网格图标并去除重复图标，在 Mac 主窗口视频编码前填充圆角 |
| `src/remote_app/controller.rs` | 区分投射结束和独立连接结束，按文档保留多个窗口，从下方应用区去重并验证图标大小 |
| `src/remote_app/windows.cc`、`src/remote_app/controller_macos.mm` | 用原生分组网格替换单列选择器，区分关闭投射和关闭选择器的操作。桌面工具栏入口只展示可选窗口 |

P12 相对 P11 只调整远程应用的四个原生文件。普通桌面、编解码协商、音频、Flutter 入口和连接协议保持原样。

| 文件 | 现有路径与变更原因 |
|---|---|
| `src/remote_app/capture.mm` | Mac 被控端在菜单截图请求未完成时，避免连续通知把窗口枚举排到截图前面，沿用原有的 80 ms 等待上限 |
| `src/remote_app/controller_macos.mm` | Mac 主控端根据 [AppKit 修饰键事件](https://developer.apple.com/documentation/appkit/nsresponder/flagschanged%28with%3A%29)和按键状态同步左右修饰键，避免失焦后反向切换。通过 [AppKit 本地事件监听](https://developer.apple.com/library/archive/documentation/Cocoa/Conceptual/EventOverview/MonitoringEvents/MonitoringEvents.html)补发当前投射窗口漏掉的 Command 组合键抬起，结束会话时移除。首帧之前或从黑边发起的点击不投递，允许在画面外结束拖动 |
| `src/remote_app/windows.cc` | Windows 主控端在主窗口还没有画面时拦截鼠标输入，保留已捕获的拖动释放 |
| `src/remote_app/capture_windows.cc` | Windows 被控端自动打开单一结果时保留选择器仍在使用的窗口编号，复用前校验窗口和所属进程、线程。多文档选择或刷新时仍替换目录 |

在 Windows 实机复核时，保留原选择器，启动一个尚未运行的单窗口应用，再从原列表打开另一窗口。应能直接投射，无需按 F5。重复选择同一窗口应激活现有投射。

P11 相对 P10 的实现只涉及以下三个文件，普通桌面、登录协议、Flutter 入口和服务端部署均保持原样。

| 文件 | 现有路径与变更原因 |
|---|---|
| `src/remote_app/host.rs` | 两个平台的应用发送按本地出队节奏继续，不受桌面逐帧确认配置影响。避免静止窗口反复编码，保留解码回退和变尺寸首帧 |
| `src/remote_app/capture.mm` | Mac 被控端并行检查权限和枚举，优先处理菜单截图。静止窗口保持原流，音频跟随相同窗口流，会话退出时有界等待系统完成释放 |
| `src/remote_app/audio_macos.h` | 将音频输出接入当前窗口流，排除同一启动器下可能混音的进程，关闭声音时不影响视频 |

P10 相对 P9 的增量如下。未调整 ID 服务器、中继、桌面采集器、子模块和 Flutter Rust Bridge 接口。

| 现有文件 | 路径及变更原因 |
|---|---|
| `flutter/lib/common/widgets/peer_card.dart`、`toolbar.dart`、`src/lang/*.rs`、`flutter/test/remote_app_test.dart` | 按主控端和对端平台开放设备菜单与桌面工具栏入口，去掉仅适用于 Mac 被控端的提示，覆盖双向连接的独立会话测试 |
| `src/ui_session_interface.rs`、`src/client/io_loop.rs` | 允许 Mac 发起请求。登录时核实对应平台和能力，独立连接不交给普通音频播放路径 |
| `src/server/connection.rs` | Windows 声明窗口能力，使用当前会话。两个平台的独立连接均不订阅显示器和整机音频，音频撤权时通知采集线程并拦截待发包 |
| `libs/base/protos/message.proto`、`src/server/audio_service.rs` | 增加可选应用音频和请求字段，复用现有 Opus 编码及静音检测。普通桌面的默认值和编解码逻辑保留 |
| `src/remote_app/mod.rs`、`host.rs`、`controller.rs` | 两个系统共用应用会话、编解码、键位转换、进程去重和按流播放，只有设备列表的独立连接可以请求启动及应用音频 |
| `src/remote_app/capture.mm` | 处理 Mac 无回调、流重建、菜单临时消失和音频源关闭，保留原有单窗口过滤及命中校验 |
| `build.rs`、`flutter/macos/Runner/Info.plist` | 编译对应平台的原生模块，链接系统框架，提供进程音频录制的用途说明 |

新增 Windows 原生被控端文件为 `capture_windows.cc`、`windows_apps.h`、`windows_audio.h`，Mac 原生主控端和音频文件为 `controller_macos.mm`、`audio_macos.h`、`process_audio_macos.h`，均位于 `src/remote_app/`。

P9 相对 P8 的变更如下。

| 现有文件 | 影响范围及原因 |
|---|---|
| `libs/scrap/src/common/codec.rs`、`src/server/video_service.rs` | 将普通桌面的编解码协商、真彩判断和内存输入配置分离为共享函数。桌面仍使用所有订阅方的协商结果并保留原有 VRAM 优先级 |
| `src/server.rs`、`src/server/connection.rs` | 允许应用模块实例化原版 VideoQoS，向活动的应用连接传递取帧和 TestDelay 反馈。保留原有桌面通知 |
| `libs/base/protos/message.proto` | 追加解码能力、本地发送节奏、窗口几何和输入信息。保留既有字段编号 |
| `src/client.rs`、`src/client/io_loop.rs`、`src/ui_session_interface.rs` | 复用原版硬件配置加载。设备列表和桌面工具栏入口均从当前会话取得能力和偏好，应用消息交给有界接收队列 |
| `src/remote_app/host.rs`、`src/remote_app/capture.mm` | 处理窗口编码、取帧、降级、Mac 窗口几何、菜单和输入。输入校验失败只影响当前事件 |
| `src/remote_app/controller.rs`、`src/remote_app/windows.cc`、`build.rs` | 选择解码器、处理 Win32 每显示器 DPI、尺寸同步、按键设置和文本提交，链接系统输入法库 Imm32 |

P8 沿用 P7 的设备菜单、独立登录和桌面隔离逻辑。以下是 P8 相对 P7 的增量。

| 文件 | 影响范围及原因 |
|---|---|
| `libs/base/protos/message.proto` | 给既有 List、Catalog 增加目录选项和应用条目，新增 Launch。复用窗口目录、Open 和 Closed 返回选择结果、开始采集和取消等待 |
| `src/remote_app/host.rs` | 在应用采集线程核实独立会话、管理一次启动等待和超时，沿用窗口编码及权限撤销流程 |
| `src/remote_app/capture.mm`、新增的 `src/remote_app/applications.h`、`build.rs` | 维护会话内的本机应用目录，后台启动并匹配窗口，确保修改原生头文件后重新编译 |
| `src/remote_app/controller.rs`、`src/remote_app/windows.cc` | 现有 Win32 窗口列表新增搜索和状态显示。独立会话可以选择已安装应用，核对启动响应后打开或激活投射窗口。普通桌面入口仍只能选择窗口 |
| `src/lang/*.rs` | 为选择器、启动进度和错误提示增加语言键，提供简繁中文并保留英文回退 |

以下是 P1 至 P7 已涉及的共享路径。

| 现有文件 | 变动原因及影响 |
|---|---|
| `build.rs`、`src/lib.rs` | 仅在 macOS 和 Windows 的 Flutter 构建中编译原生模块并链接系统库 |
| `libs/base/protos/message.proto` | 增加应用消息、登录前能力、登录类型和确认标志。保留既有字段编号 |
| `src/server/connection.rs` | 登录时隔离会话类型，控制权限、服务订阅和两条发送队列，防止传输桌面画面 |
| `src/client.rs`、`src/client/login_method.rs` | 区分应用登录和请求批准，登录前检查对端能力，带上画质和剪贴板设置 |
| `src/client/io_loop.rs` | 核实独立登录响应，启动窗口选择器，拒绝桌面帧，隔离文件剪贴板和传输任务 |
| `src/flutter.rs`、`src/ui_session_interface.rs` | 为同一设备隔离两类连接，跳过桌面分辨率初始化、等待首帧和文件剪贴板，退出时通知界面 |
| `flutter/lib/common/widgets/peer_card.dart` | 在设备菜单和请求批准子菜单增加独立连接入口，保留地址簿密码处理 |
| `flutter/lib/common/widgets/toolbar.dart` | 在已连接的普通桌面保留原有 P1–P6 的「应用」入口 |
| `src/lang/*.rs` | 添加设备菜单和错误消息的翻译键，填入简体与繁体中文，其他语言沿用英文回退 |

原生窗口采集、控制、解码和显示在 `src/remote_app/`。设备列表专用的认证界面和会话清理在 `flutter/lib/common/widgets/remote_app.dart`。无需变更 hbbs、hbbr 或数据库。
