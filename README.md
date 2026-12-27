# ePass 远程副屏

通行证连接电脑后，在「设置 → 连接与设备 → USB 模式 → USB 副屏」启动独立应用。该入口只显示在 USB 模式选单里，每次连接都要手动选择。电脑停止共享后回到副屏等待页。短按机身键打开菜单，选择「退出 USB 副屏」返回主界面。

「应用 → 无线副屏」仍由系统接收器 `/usr/bin/epass-remote-disp --wifi` 启动。Android 管理器通过 BLE 请求主界面退出，由 S01app 启动 `--wifi-managed`，管理热点关闭后自动退出。该方式不显示网络选择页，热点由手机管理器释放。托管入口只接收由手机经 BMC 和文件服务发起的交接，六秒内有效且只能使用一次。热点已切换、请求过期或组件不支持时会退出，请返回主界面重新发起。升级时应同时更新 BMC、文件服务和副屏接收器。

在 Android 管理器开启「投屏时使用蓝牙键鼠」并完成系统配对后，可使用下方的滚轮、按键、移动鼠标和字符输入功能。无线接收器将报告写入 D1s 的 `ble_request`，C3 通过加密 BLE HID 通知发送给管理热点所有者。扫码或手动令牌连接不启用反控。

## ePass 端操作

- 主画面上，上下滑动触摸条发送滚轮，轻触发送鼠标左键，按住发送鼠标右键。
- 短按机身键打开或收起悬浮菜单。菜单内上下滑动选择，轻触确认，长按触摸条返回。
- 收到视频后选择「输入字符」打开 epass-ime。每个字母先选组再点对应行。第 2 段上滑切换大小写，第 3 段下滑退格。按住滑选符号，静止 1.2 秒打开功能页，点第 4 段发送 Enter，第 1 段下滑发送 Tab，第 3 段下滑退出。按键立即发送，菜单按美式布局标记，实际字符和中文输入由主机布局与输入法决定。
- 「移动鼠标 X 轴」下，上滑左移、下滑右移。「移动鼠标 Y 轴」下，上滑上移、下滑下移。
- 「允许触控输入」默认为开。关闭后，主画面的滚轮和左右键停用，字符输入和光标移动仍可在菜单中操作。
- 「断开连接」结束当前投屏，USB 副屏重新枚举并回到等待页，可在电脑上重新启动投屏。「退出 USB 副屏」结束应用。

## Windows 10 / 11 x64

将 ePass 连接到电脑，在 ePass 的 USB 模式选单里选「USB 副屏」，然后双击 **EPASS_DISPLAY** 光盘上的 **epass-cast.exe**。确认 Windows 的 UAC 后，会自动出现 720×1280 的纵向独立扩展桌面，横向为 1280×720，目标为 60 帧/秒。运行期间，任务栏通知区域会显示 ePass 图标（可能在折叠区）。右键点图标，选「退出」即可结束投屏。

在 Windows「设置 → 系统 → 显示」中选中 ePass 副屏可调整「显示方向」。横向、纵向及各自的翻转方向均在当前会话生效，画面与鼠标一起旋转。缩放档位由 Windows 按当前显示模式决定，本机在原生 720p 下只提供 100%，缩放下拉框呈灰色。

每次扩展屏会话使用一次管理员授权。退出、USB 断开或投屏进程异常结束后，辅助进程撤回副屏，卸载本次安装的适配器和驱动包。若两个进程同时被强制终止，下一次启动投屏会恢复清理，也可在没有设备时运行 `epass-cast.exe --cleanup`。电脑已安装 Amyuni 驱动时只撤回本次创建的屏幕。视频传输使用系统 WinUSB，触控输入使用系统 USB HID 鼠标和键盘驱动。

Windows EXE 内置 Amyuni Technologies 的 USB Mobile Monitor Virtual Display v2 原版 INF、签名目录 CAT 和 x64 驱动 DLL。辅助进程在管理员目录临时解出这三项，Windows 安装驱动后即删除暂存文件。客户端 EXE 尚未做 Authenticode 签名，UAC 可能显示「未知发布者」。[原厂驱动包](https://www.amyuni.com/downloads/usbmmidd_v2.zip)

<details>
<summary>Amyuni 原厂许可</summary>

Copyright 2014-2021 Amyuni Technologies Inc.
https://www.amyuni.com

This software is provided 'as-is', without any express or implied warranty. In no event will the authors be held liable for any damages arising from the use of this software.
By using this software, you accept to be prompted with an advertisement page which is not always under the control of the author. A fully commercial version is available for users who do not wisth to see those advertisements.

Permission is granted to anyone to use this software for any purpose subject to the following restrictions:

1. The origin of this software must not be misrepresented; you must not claim that you wrote the original software.
   If you use this software in a product, an acknowledgment in the product documentation would be required.
2. Altered versions must be plainly marked as such, and must not be misrepresented as being the original software.
3. This notice may not be removed or altered from any distribution.

</details>

可选命令行参数如下。

- `epass-cast.exe --display primary` 直接镜像主屏，使用同一个托盘退出入口。镜像已有屏幕无需管理员授权。
- `epass-cast.exe --list` 列出显示器。用 `--display \\.\DISPLAY1` 指定要镜像的显示器，`--display virtual` 创建临时扩展屏。
- `epass-cast.exe --display virtual --frames 600` 在板端确认 600 帧后自动退出并清理。定帧模式将帧数、耗时、平均帧率和采集后端写到标准输出。桌面连续静止 250 毫秒后可复用上一帧来完成测试，测流畅度请使用持续运动的画面。

配套接收器提供实时翻页计数。有待显示的帧但计数持续 6 秒没有进展，客户端会结束投屏并清理。旧版接收器仍通过结束回执确认总帧数。

客户端优先通过 DXGI Desktop Duplication 采集，显卡不支持时使用 GDI。采集、x265 软件编码和 USB 写入并行。平时投屏时，DXGI 只提交更新过的画面，静止时通过心跳维持会话。

在 Linux 上运行 `sh windows/build.sh /tmp/epass-windows` 可构建 Windows 客户端。需要 MinGW-w64 x86-64 POSIX C++、CMake、Ninja、NASM、Python 3、UPX、unzip 和 curl。依赖按 SHA-256 校验。构建目录另行生成 `windows-source.tar.gz`，包含客户端、x265、libyuv 的源码及构建脚本。

设备发行包统一在 Linux 构建。Buildroot 的 `epass-remote-disp` 包编译板端接收器、Linux 客户端和 Windows x64 客户端，再把两个客户端及本说明打进 `/usr/share/epass-remote-disp/drivers.iso`。Windows 客户端由 MinGW-w64 交叉编译，内嵌原厂已签名的虚拟显示驱动，USB 接口使用系统 WinUSB。改动 Windows 客户端后，可先把单独构建出的 EXE 带到 Windows，连接真机验证扩展屏启动、板端回执和退出清理。

```powershell
.\epass-cast.exe --display virtual --frames 600 | Out-Host
```

## USB 副屏应用的构建与安装

先更新到支持 `appconfig.json` 顶层 `usb_mode` 的主界面和支持 `usbaioctl acquire display` 的 USB 服务。独立应用需要系统提供 FunctionFS、USB HID 和大容量存储模块。主界面以 `--usb` 启动应用包内的 `usb_display`，接收器从自身所在目录加载 `drivers.iso`。安装到 NAND 或 SD 后均不依赖系统副屏组件中的二进制和驱动盘。

在 `buildroot-next` 下执行 `make -j16 epass-remote-disp`。默认安装包括系统接收器、兼容光盘和独立应用目录 `/app/usb_display`。单独制作应用包时，在本仓库根目录执行以下命令。`SDK` 指向已安装相关开发库的 Buildroot `output/host` 绝对路径。

```sh
. "$SDK/environment-setup"
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE="$SDK/share/buildroot/toolchainfile.cmake"
cmake --build build --target usb_display --parallel 16
epntool package pack build/apps/usb_display --feed dist
```

默认重新构建光盘所需的客户端。只修改板端接收器时，可在配置阶段加 `-DCAST_DRIVER_ISO="$ISO"`，其中 `ISO` 是已有客户端光盘的绝对路径。该文件会随应用一同打包。用 `-DCAST_DRIVER_ISO=` 恢复默认构建。若要暂存全部安装内容，先构建默认目标，再执行 `DESTDIR="$PWD/stage" cmake --install build --strip`，应用包源目录为 `stage/app/usb_display`。

通行证切换到「设置 → 连接与设备 → USB 模式 → 管理 APP」，确认连接到目标设备后，执行 `epntool package install usb_display --feed dist --scope app`。旧版主界面仍可调用 `/usr/bin/epass-remote-disp --usb` 和 `usbaioctl display`。更新系统接收器时，先运行 `epntool sync-apps --only epass-remote-disp --dry-run` 检查同步范围。

独立应用先检查驱动盘，再取得副屏互斥锁和 `/run/epass-usb-plugin.lock`。USB 服务接受 `acquire display` 后，应用创建 `epass-display`，启动视频、驱动盘和键鼠接口。服务拒绝请求时，应用原样退出。正常退出时先解绑并清理各接口，再释放锁，由 USB 服务恢复管理功能。主机运行 `python3 tests/test_usb_plugin.py` 可用临时目录模拟服务交接、互斥、异常退出和旧版兼容流程。

## Linux

将 ePass 连接到电脑，在 ePass 的 USB 模式选单里选「USB 副屏」。在 Linux 电脑上打开 **EPASS_DISPLAY** 光盘，双击 **epass-cast**，按桌面提示确认屏幕共享。第一帧到达后，ePass 会从等待提示切换到桌面画面。可通过桌面的屏幕共享指示器结束共享。

默认由桌面门户创建扩展屏，共享时在桌面确认。KDE 通过 kscreen-doctor 将新建的输出设为 720×1280、60 Hz。横放时用 `--rotate left` 或 `right`，KDE 的新输出会设为 1280×720。其他桌面可手动选择对应模式。镜像已有屏幕用 `--source monitor`，X11 桌面可用 `--source x11`。

Linux 客户端默认使用 `--encoder auto`，依次尝试 VA-API、NVIDIA NVENC 和 CPU（x265）。某个编码器启动失败或 5 秒内没有输出完整首帧时，客户端会尝试下一种。首帧发出后，KDE 桌面通知会显示实际使用的编码方式。投屏过程中不会自动更换编码器。结束投屏时，客户端先通知编码器退出，等待半秒后仍未结束则强制停止。若再等半秒仍未退出，客户端会报告超时并继续释放显示、网络和 USB 资源。用 `--encoder va`、`--encoder nv` 或 `--encoder cpu` 可固定编码器，失败时直接退出。

KDE 扩展屏尝试 VA-API 时，客户端会用合成画面检测本机 GStreamer 能否切换分辨率。若检测失败或超时，客户端会自动启用兼容模式，继续尝试由 VA-API 完成画面转换和 HEVC 编码。

取消共享、关闭电脑客户端或拔线后，ePass 回到等待页，可再次双击开始。客户端异常消失时，设备在约 15 秒后回收旧会话。

光盘上的客户端是构建机 CPU 架构的 musl 静态 C 程序，内含 libusb 和 D-Bus 客户端。编码子进程使用桌面发行版的 GStreamer 和 GPU 驱动。Debian/Ubuntu 需要 `gstreamer1.0-tools gstreamer1.0-pipewire gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-plugins-bad`，KDE 自动设置分辨率还需要 `kscreen-doctor` 和 `jq`。可用 `gst-inspect-1.0 vah265enc` 和 `gst-inspect-1.0 vapostproc` 检查 VA-API 路径，用 `gst-inspect-1.0 nvh265enc` 和 `gst-inspect-1.0 x265enc` 分别检查 NVENC 和 CPU 编码插件。

USB 权限不足时，客户端通过系统授权窗口请求仅向当前用户开放本次连接的设备节点，需要主机有 polkit 认证代理、pkexec 和 setfacl。也可一次性添加以下 udev 规则并重新连接。

```sh
echo 'SUBSYSTEM=="usb", ENV{DEVTYPE}=="usb_device", ATTR{idVendor}=="1d6b", ATTR{idProduct}=="0205", ATTR{product}=="ePass USB Display", TAG+="uaccess"' | sudo tee /etc/udev/rules.d/70-epass-display.rules >/dev/null
sudo udevadm control --reload-rules
```

```sh
./epass-cast --source test --frames 600
```

两端按访问单元传输。每条消息含独立的 8 字节 bulk OUT 头（4 字节标签、32 位小端长度），随后是单独提交的负载。CFG1 携带 hvcC，HEV1 携带单 slice、无 B 帧的 8-bit HEVC hvc1 访问单元，PING 在等待授权及桌面静止时保持连接，END1 结束。设备在 bulk IN 返回成功翻页的 32 位小端帧数。

在 Linux 源码目录运行 `sh linux/build.sh /tmp/epass-cast` 可单独构建客户端。需要 musl-gcc、Meson、Ninja、make、pkg-config、Linux UAPI 头、xxd 和 curl。首次构建下载并校验 libdbus 和 libusb 源码，后续使用本机缓存。设备构建会把生成的主机程序放入 ISO。D1s 内核启用模块卸载，驱动盘由 `usb_f_mass_storage.ko` 提供，进入应用时加载，退出拆除 gadget 后卸载。

## Wi-Fi

打开应用列表中的「无线副屏」。选择「使用已保存的 Wi-Fi」或「创建临时热点」。要保存局域网，请先到主界面「设置 → 连接与设备 → 无线网络」试连。连接失败可重试或手动选择另一种方式。电脑使用与 ePass 互通的网络。用等待页显示的地址和手动连接令牌启动 Linux 客户端。

```sh
EPASS_WIFI_TOKEN='屏幕显示的令牌' ./epass-cast --url '屏幕显示的地址' --encoder cpu
```

短按实体键打开菜单。等待页显示 AP/STA 组合码，票据有效期为 120 秒，可通过「刷新配对码」提前生成新码。手动启动时，退出副屏会释放本次连接。重新进入可另选连接方式。

### Android 手机

在 Android 10 或更高版本安装 ePass 投屏。打开 ePass 的「无线副屏」，从手机 App 点「扫码连接」。扫组合码时，手机会按码内信息申请加入 ePass 热点，或通过当前局域网配对。看到设备标识后，点「开始投屏」并确认系统屏幕共享。切到其他 App 后仍可投屏，停止时手机显示设备回执的帧数。

可以扫等待页的组合码，或按等待页提供的热点名称和密码加入 Wi-Fi。已在同一局域网时也可直接点「手动连接」，填写地址和屏幕上两行合计 32 位的令牌。扫码票据过期时，在 ePass 上刷新配对码。

手机镜像使用 720×1280 的 HEVC 画面。系统编码器目标为 30 帧/秒，缺少兼容编码器时使用随 App 提供的 x265 软件编码，目标为 15 帧/秒。实际帧率随画面更新、手机性能和 Wi-Fi 吞吐变化。

在 `android/` 下运行 `./gradlew assembleDebug testDebugUnitTest`。使用 JDK 17 或 21、Android SDK 36.1、NDK 27.3.13750724 和 CMake 3.22.1。首次构建会下载并校验与 Windows 客户端相同的 x265 源码。调试 APK 输出在 `build/outputs/apk/debug/ePassCast-debug.apk`。App 包名为 `cc.iccmc.epass.cast`。系统相机直接打开 App 还需域名所有者在 `epnext.iccmc.cc/.well-known/assetlinks.json` 为发行签名配置关联，App 内扫码可独立使用。
