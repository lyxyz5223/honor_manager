# Honor Manager

面向 Windows 的荣耀笔记本硬件管理工具。提供原生图形界面、系统托盘、命令行和按需运行的本机后台，使用 C++20、CLI11 和原生 WMI。

## 功能

- 电池与供电：充电上限预设、自定义阈值、解除充电保护，查看供电来源、充电器状态和固件告警
- 性能与散热：性能模式、HUNTER 模式、风扇档位，查看 CPU 与电池温度和两路风扇转速
- 显示：内屏亮度、刷新率、护眼模式、保持亮屏、外接显示器亮度控制，以及荣耀色彩预设与 ICC 配置
- 键盘与开盖：背光亮度与自动模式、背光超时、Fn Lock、开盖开机
- 触控：触摸屏开关，触控板震动强度、按压灵敏度与手势
- 音频与隐私：麦克风静音与指示灯同步、摄像头开关、扬声器音效和麦克风拾音模式
- 桌面与后台：原生图形界面、系统托盘、命令行、按需运行的本机后台，以及普通或管理员自启动

## 构建

需要 CMake 3.20 或更新版本，以及支持 C++20 的 Windows C++ 工具链。仅支持 64 位（x64）构建。CMake 优先使用本地 CLI11 2.4 或更新版本，首次在线构建可自动获取 CLI11 v2.4.2。

```powershell
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

使用 MinGW 时，配置命令可加上 `-G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release`。离线构建可通过 `-DCLI11_DIR=<包含 CLI11Config.cmake 的目录>` 使用预装的 CLI11，或通过 `-DFETCHCONTENT_SOURCE_DIR_CLI11=<CLI11 源码目录>` 使用已有源码。

## 打包

在项目目录运行 `tools/Package.ps1`，脚本会构建 Release，并把安装包和免安装 ZIP 都输出到 `build/packages/`。生成安装包需要安装 NSIS 3.03 或更新版本。只生成 ZIP 时使用 `-Format Portable`，只生成安装包时使用 `-Format Installer`。

```powershell
.\tools\Package.ps1
.\tools\Package.ps1 -Format Portable
.\tools\Package.ps1 -Format Installer
```

安装包提供开始菜单快捷方式及卸载入口。免安装版解压后运行 `honormanager-gui.exe`，同目录下的 `honormanager.exe` 也可在终端运行。升级或重新打包前，请停止 Honor Manager 后台，并从托盘退出 GUI，以免正在运行的文件被锁定。

## 使用

### 图形界面

将 `honormanager-gui.exe` 和 `honormanager.exe` 放在同一目录，双击 GUI。左侧导航包含电池、性能与开盖、显示、键盘、触控、音频与隐私六页。「性能与开盖」显示 CPU 和电池温度、两路风扇实际和目标转速，并为支持的设备提供 HUNTER 风扇 1–5 档读取和设置。点击「启动后台」可启动普通权限的服务器，也可以连接已运行的服务器。连接后，同一按钮会变为「停止后台」，点击可正常停止后台并保留窗口。

关闭窗口会收起到 Windows 系统托盘。左键点击托盘图标可重新打开窗口，右键菜单按电池、性能、显示、键盘、触控和音频分组，可直接应用常用开关和预设。「性能与开盖」可直接切换智能、高性能和 HUNTER，也可设置 HUNTER 风扇 1–5 档。自定义充电区间、外屏、刷新率、ICC 和自启动可从菜单直达设置页。右键打开时会读取状态，并给能读回且与快捷项匹配的设置打勾。悬停提示显示后台状态、性能模式、HUNTER 风扇档位、电量、供电、内屏亮度和麦克风静音。托盘也可以启停后台或以管理员权限启动后台。「退出界面」会关闭 GUI 并移除托盘图标，后台继续运行。「退出并关闭后台」会先请求后台正常停止，再关闭界面。

在「启动设置」可为当前 Windows 账户启用登录自启动。普通模式由注册表启动项运行 GUI，GUI 收起到托盘并拉起普通后台。管理员模式在保存时通过 UAC 注册计划任务，登录时任务直接运行同目录的 `honormanager.exe server run --scheduled`，注册表启动项负责启动托盘 GUI。手动双击 GUI 仍会显示设置窗口。已经设置过管理员自启动的用户可在此页重新保存，让原有计划任务改为直接运行后台。任务可按需运行，在电池供电或离线时也可运行，并且没有运行时限。切换到普通后台或关闭自启动会删除此账户的管理员任务。移动、升级或卸载前，请先关闭管理员自启动并停止后台。

GUI 只在打开页面、刷新、切换显示器或完成设置后读取状态。每次刷新色彩页都会重新读取当前 ICC 关联和 Intel 显示颜色表，并与本程序上次应用的结果核对。亮度滑块在松开鼠标或调节按键时提交。若功能需要更高权限，点击「管理员启动后台」并在 Windows UAC 中确认。用同一个 Windows 账户授权。已有普通后台会在授权后退出，再由管理员后台接管，依附于旧后台的临时功能随之结束。取消授权会保留当前后台。

### 命令行

`honormanager.exe` 同时提供 CLI 和后台进程。常规硬件命令由 CLI 通过本机 Windows 命名管道发送，后台进程依次执行命令并返回标准输出、错误输出和退出码。

```text
honormanager --help
honormanager --version
honormanager server start
honormanager server status
honormanager battery get
honormanager battery set --start 40 --stop 70
honormanager battery preset home
honormanager battery disable
honormanager server stop
```

`server start` 在后台启动进程，关闭启动它的终端后仍可使用。`server run` 在前台运行，便于排查启动问题。服务空闲时等待 CLI 连接，`server status` 显示运行状态和进程 ID。需要查询当前供电时可运行 `honormanager sensors power`。一次性调试可用 `honormanager --direct battery get` 在当前进程直接执行。只读诊断可运行 `honormanager diagnose`，输出机型、SKU、BIOS、固件门禁、当前权限和触控板 HID 能力，便于排查和反馈问题。

管道按 Windows 用户和登录会话命名，只开放给启动服务器的账户，并拒绝远程连接。硬件操作使用服务器进程的权限。若 WMI 返回权限不足，先停止当前服务器，再从管理员终端运行 `honormanager server start`。同一账户和会话中的客户端发出的硬件命令随后会按该服务器的权限执行。

电池阈值使用整数百分比，开始阈值必须小于停止阈值。预设 `home`、`office`、`travel` 分别对应 40–70%、70–90%、95–100%。`battery disable` 执行固件的两步解除流程，最终回读应为 0–100%。

| 功能 | 命令 |
| --- | --- |
| 键盘背光 | `backlight get`、`backlight set <off\|low\|high\|auto>`、`backlight timeout <0–300 秒>`、`backlight timeout-get`（DRA-XX / C233 / BIOS 1.14 及更新版本） |
| 开盖开机 | `lid-power get`、`lid-power set <off\|on>` |
| Fn Lock | `fn-lock get`、`fn-lock set <multimedia\|function-keys>` |
| 固件性能模式 | `performance get`、`performance set <smart\|performance>` |
| 温度和风扇 | `sensors temperature`、`sensors fan <1\|2>` |
| 供电 | `sensors power`、`sensors charger` |

`sensors charger` 同时显示 Windows 供电来源、识别到的接口类型和 USB‑C PD 协商功率。固件报告合约时显示 `adapter=usb-c-pd`。在满足代码放行规则 `DRA-XX / C233 / BIOS 1.14 及更新版本` 时，只有接电、两路 USB‑C 均无合约且圆口查询命中时才显示 `adapter=barrel`。圆口适配器额定瓦数以及原装状态仍无已确认的读取方式。缺少 WMI 权限时，供电来源仍可查询，PD 状态会显示 `access_denied`。PD 协商瓦数不代表适配器实时输出或电池充电功率。

后台监听荣耀固件的充电器事件。通过后台运行 `sensors charger` 可以读取 `warning` 和 `warning_monitor`，GUI 电池页也会在打开或刷新时显示告警。事件 0x296 记为 `weak_or_nonstandard`，表示固件报告功率不足或非标配。断电时清除本次连接的告警。 `none_observed` 只表示监听期间没有收到告警。用 `--direct` 查询时，事件监听状态为 `inactive`。

在满足代码放行规则 `DRA-XX / C233 / BIOS 1.14 及更新版本` 时，可用 `sensors charger-diagnostics` 采集固件的 `adapter_raw` 原始值，用于对照不同适配器。该字段的含义仍待验证。

开启高性能模式要求接通电源，且已知的电池电量至少为 20%。GUI 在支持的机型上可切换到 HUNTER，其他机型仍可查询固件报告的档位。支持读回的设置会核对固件返回的当前值。背光超时设置成功表示固件已应答；在满足代码放行规则 `DRA-XX / C233 / BIOS 1.14 及更新版本` 时可用 `backlight timeout-get` 读取，其他机型暂不支持回读。传感器返回 `unknown` 表示当前没有可用读数。

### HUNTER 模式

HUNTER 模式的代码放行规则为 `DRA-XX / C233 / BIOS 1.14 及更新版本`；这是放行条件，不表示已在每个 BIOS 版本上验证。当前真机验证记录为 `DRA-XX / C233 / BIOS 1.15`，在该版本上完成了只读查询、高性能与 HUNTER 切换、风扇 1–5 档、背光超时回读和充电器诊断；其他满足规则的 BIOS 版本尚未逐版实测。要求接通交流电且电量读数至少 20%。进入前先切到普通高性能，并核对已接荣耀原装 200 W 适配器或荣耀 135 W PD 适配器。通过选项确认所用适配器，程序同时检查 Windows 的供电状态。两次调用可以在管理员后台执行，也可在管理员终端加上全局 `--direct` 执行。

```text
honormanager performance experiment hunter --confirm-oem-adapter
honormanager performance get
honormanager performance experiment performance
```

切换只发送一次目标档位命令，按固件回读判断结果，回读不符时返回退出码 6。已在 `DRA-XX / C233 / BIOS 1.15` 上通过 CLI 实测高性能和 HUNTER 之间的切换。GUI 的「性能与开盖」页进入 HUNTER 时会提示核对适配器。从智能模式发起时，后台直接向固件发送 HUNTER 命令。CLI 可使用 `performance experiment hunter --from-smart --confirm-oem-adapter` 执行同一流程。

退出 HUNTER 时，在 GUI 选择智能或高性能，后台直接发送目标档位命令。CLI 使用 `performance experiment smart` 或 `performance experiment performance`。

### HUNTER 风扇预设

```text
honormanager performance fan get
honormanager performance fan set 1 --confirm-oem-adapter
honormanager performance fan set 5 --confirm-original-200w
```

设置只开放在匹配机型的 HUNTER 状态，支持已观察到的 1–5 档。1–3 档要求确认使用受支持的适配器，4–5 档要求用 `--confirm-original-200w` 单独确认连接了原装荣耀 200 W 适配器。该选项是操作者确认，程序不检测适配器型号。输出中的 `firmware_acknowledged=true` 表示固件在设置应答中回显了请求的档位，`verified_preset` 表示独立读回已确认该档位。`get` 在匹配机型的 HUNTER 状态使用 `07 0D` 独立读取当前档位，同时读取两个风扇的实际与目标 RPM。机型、性能模式或返回值不匹配时，当前档位显示 `preset=unknown`。实际转速可能晚于档位变化。管理员 PowerShell 中可用 `tools/Observe-FanRpm.ps1` 短时记录变档前后的档位、转速和原始数据。

**未解决异常**：在 `DRA-XX / C233 / BIOS 1.15` 上设置 1 档时，写入应答立即读回为 1，约 3 秒后独立读取变为 3。该现象尚未在关闭或卸载官方荣耀电脑管家后复测（有反馈认为冲突来自电脑管家）；因此五个档位的持续读回尚未确认稳定，待排除电脑管家干扰后补测。

要对照五档读回，可在接入原装 200 W 适配器、电脑管家开放五档时，用已安装 Frida 的管理员 Python 运行 `tools/Observe-HunterWmi.py --fan-readback`。脚本把手动选择和重新打开「性能管理」分别标记，记录电脑管家显示的档位和 CLI 实测结果，并提示恢复原档位。日志保存在项目的 `build-observations` 下。要只观察写入流程，可运行 `--fan`，并在确实开放五档时加上 `--five-levels`。

## 显示、触控和音频

下表中的命令均以 `honormanager` 开头。

| 功能 | 命令 |
| --- | --- |
| 内屏刷新率 | `display refresh list`、`display refresh get`、`display refresh set 120` |
| 内屏亮度 | `display brightness get`、`display brightness set 60` |
| 外屏 DDC/CI | `display ddc list`、`display ddc get 1`、`display ddc set 1 60` |
| 保持亮屏 | `display awake <on\|off>` |
| 护眼 | `display eye-care <off\|cool\|standard\|warm>` |
| 色彩与 ICC | `display color <srgb\|p3\|native\|off>`、`display icc get`、`display icc set Photography.icc`。其他色彩预设见 `display color --help` |
| 触摸屏 | `touchscreen get`、`touchscreen set <on\|off>` |
| 触控板 | `touchpad haptics <low\|medium\|high>`、`touchpad pressure <low\|high>` |
| 触控板手势 | `touchpad gesture <brightness\|volume\|quick-settings\|corners> <on\|off>` |
| 触控板诊断 | `touchpad diagnostics`，查询 HID 集合和报告长度 |
| 麦克风静音与灯 | `audio mic get`、`audio mic set <muted\|unmuted>`、`audio mic sync <on\|off>` |
| 摄像头 | `camera get`、`camera set <on\|off>` |
| 扬声器音效 | `audio speaker get`、`audio speaker set <smart\|movie\|music\|game\|call>` |
| 麦克风拾音 | `audio pickup get`、`audio pickup set <single\|group\|ambient>` |

保持亮屏、护眼、色彩模式、处理触控板事件以及持续同步麦克风灯需要运行服务器。触控板手势读取 HID 报告。`audio mic get` 和 `audio mic set` 读取、设置的是 Windows 默认麦克风的静音状态，不是硬件麦克风隐私开关。F7 指示灯只能写入，固件没有提供回读；`audio mic sync on` 让后台监听 Windows 麦克风静音变化和默认输入设备切换，并把变化同步到指示灯。关闭后，只有通过本程序修改静音时才同步灯光，其他位置导致的静音变化不会更新指示灯。触控板重新连接后需重新执行相应手势命令。右边缘音量手势由触控板固件执行。

正常执行 `server stop` 时会释放亮屏请求并尝试恢复本次会话保存的 gamma、Intel LUT 和 ICC 关联。色彩模式依赖 SDR 内屏、兼容 Intel 驱动和已安装的荣耀 ICC。手动执行 `display icc set` 则会保存当前用户的 Windows ICC 关联。色彩页刷新时同时核对 ICC 关联与 Intel 颜色表；任一项与本程序上次应用的结果不一致，就不再显示原来的选中项，驱动读取失败时显示无法确认。核对依赖后台进程保存的上次应用结果，后台重启后无法确认先前会话的模式。这里只能判断当前颜色表是否仍与本程序应用的一致，不能为其他软件设置的颜色表命名。DDC/CI 屏幕编号随显示器连接情况变化，切换连接后先重新列出屏幕。

触控板设置输出确认的是 HID 报告写入。摄像头开关依赖荣耀摄像头驱动读取其隐私设置，扬声器音效和拾音模式分别依赖 Nahimic 和支持的 Realtek 服务。

用 `py -3.12 .\tools\Observe-Touchpad.py --windows-status` 可以只读查询 Windows 识别到的触摸板能力，无需 Frida。在荣耀电脑管家提供对应选项的机型上，可在管理员 PowerShell 中用装有 Frida 的 Python 运行 `py -3.12 .\tools\Observe-Touchpad.py --setting haptics`，按提示修改单项并恢复。日志保存到 `build-observations/TouchpadHid-*/touchpad-hid.jsonl`。

## 日志

日志位于 `%LOCALAPPDATA%\HonorManager\logs`。`cli.log` 记录命令结果和直连错误，`server.log` 记录后台启停、请求、硬件错误和已识别的充电器固件事件，`gui.log` 记录界面启停、连接错误和自启动设置结果。时间为 UTC。每份日志到 1 MiB 时轮转，保留一份 `*.previous.log`。

## 退出码

| 退出码 | 含义 |
| --- | --- |
| 0 | 成功 |
| 1 | 本地服务器、WMI 通信或响应解析失败 |
| 2 | 参数错误 |
| 3 | 权限不足 |
| 4 | 荣耀 WMI 接口不可用 |
| 5 | 固件拒绝命令 |
| 6 | 写入结果无法确认 |

硬件命令与 WMI 调用约定参考 [Honor PC Helper](https://github.com/Wintego/Honor-PC-Helper) 和 [Honor MagicBook Helper](https://github.com/rd-zzzz/Honor-MagicBook-Helper)。`refs/` 仅供本地查阅。相关 MIT 许可见 [licenses](licenses)。各功能的可用性取决于机型和 BIOS，本项目的原生固件写入仍待真机验证。
