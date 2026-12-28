# iDroid Quest 3 visionOS

在 **Meta Quest 3**（Horizon OS）上原生运行未修改的 **visionOS** 系统——基于 [tiann/iDroid](https://github.com/tiann/iDroid)（`v0.11.0`）移植的独立 OpenXR + Vulkan 头显宿主、头显端一站式安装向导与空间手势交互项目。

无需刷机，无需 Root，无需 CPU 仿真，安装后可在头显内一站式部署并脱离电脑独立运行。

- **最新版本下载**：[GitHub Releases](https://github.com/XiaoChen8371/iDroid-quest3-visionos/releases)
- **手势与诊断文档**：[vr/tools/hand-input.md](vr/tools/hand-input.md)
- **上游项目**：[tiann/iDroid](https://github.com/tiann/iDroid)

> **重要声明**：本项目为实验性早期预览版本，**不包含任何 Apple 软件或固件**。头显端向导会在用户触发后直接从 Apple 官方 CDN 或用户自选的本地 `.ipsw` 准备系统文件；Apple、visionOS、Meta、Quest 等商标归各自权利人所有。

---

## 项目特性

- **头显端一键下载 / 本地安装向导（`SetupActivity`）**：
  - APK 内置 `libfwprep.so`、`libikernel.so`、`libgpuhost.so`、`libreims_vgpu.so`、`libreims_vgpu_compile.so`、Turnip Freedreno Vulkan 驱动及 `assets/gpu/reims-graphics.bundle/`；
  - 首次打开应用若尚未部署 visionOS，自动进入原生 Horizon OS 2D 安装向导；
  - 支持直接从 Apple CDN 按需 **HTTP Range 32 MB 分片断点续传**下载 visionOS 27.2.1（`24N124`）所需镜像（约 11.5 GB，附 CRC32 校验，支持自定义/局域网镜像 URL），也支持通过系统文件选择器**零拷贝直读本地 `.ipsw`**（`SCM_RIGHTS` 文件句柄传递）；
  - 全自动完成系统解包、dyld 共享缓存修补、IOKit 设备树注册表、APFS 数据卷格式化、GPU 驱动同步与权限引导，并内置运行/崩溃日志查看器。
- **近场食指直戳 + 远场手掌捏合 + 双手多点触控**：
  - **近场直接触控**：伸出食指接近虚拟触控平面（6DoF 臂距平面 / 曲面柱面 / 平面浮窗）即可直接敲击虚拟键盘与按钮，支持**双手同时独立输入**（对应内核 5 指多点触控槽位），配备随指尖距离缩放的近场深度光环与触碰反馈；
  - **物理防误触保护**：近场触控需伸指朝前且先在前方悬停区上膛（≥ 20 ms），带按压/抬起迟滞防抖并与捏合手势互斥；远场捏合同样保留追踪丢失防重复点击与双手防抢夺保护；
  - **远场空间操控**：支持 OpenXR 光学手势追踪（`XR_FB_hand_tracking_aim` / `XR_EXT_hand_interaction`），射线定位 + 捏合后手掌位移拖动、窗口把手悬停吸附与松手防回弹；
  - **抬头注视快捷菜单**：无需手柄或触发系统菜单即可随时安全重新居中、返回主屏或退出应用。
- **OpenXR + Vulkan 渲染稳定性与崩溃自愈**：
  - 采用非阻塞 `pending` / `ready` 帧晋升机制，Turnip 帧未就绪时平滑复用上一帧而不阻塞 `xrEndFrame` 或闪烁黑帧；
  - Vulkan `VkImage` / `VkDeviceMemory` 全部通过主线程延迟队列销毁，退出时完整释放 OpenXR Passthrough 与 Vulkan 句柄，避免跨线程崩溃与重入泄漏；
  - `VrStandaloneHost` 自动同步 `reims-graphics.bundle` 与系统偏好、等待旧进程释放 `27194` 端口，并在 `gpu-host` / `ikernel` 异常退出时自动归档 `last-crash-*.log` 并尝试自动重启恢复；
  - 将 Quest 3 Turnip 未固定 Guest GPU 地址重映射补丁纳入 `gpu/patches/reims-vgpu/series`，完整支持源码复现。
- **头显端系统桥接**：内置 `VrHostLinks`（Wi-Fi 信息/扫描、DNS、电池电量）与 `VrAudioLink`（低延迟扬声器音频），同 UID 通信，无需常驻 ADB。

---

## 操作方式

### 1. 裸手近场直戳（虚拟键盘 / 按钮）

| 操作 | 动作 |
| --- | --- |
| 悬停对准 | 伸出左/右手食指靠近眼前触控平面，出现随距离缩放的青白深度光环 |
| 直接点击 / 打字 | 食指轻戳穿透平面即可触发按下，撤回即抬起；**支持左右手同时输入** |
| 防误触机制 | 需由前向后自然靠近触发，追踪丢失或握拳/捏合时不会误触 |

### 2. 裸手远场操控（窗口操作 / 滚动）

| 操作 | 动作 |
| --- | --- |
| 移动指针 | 双手自然放置于舒适区，以手部射线指向目标 |
| 点击 | 拇指与食指轻捏并松开 |
| 拖动 / 滚动 | 捏住后移动手掌（支持窗口把手吸附与松手防回弹） |
| 换手 / 重识别 | 追踪丢失重新识别或换手时，先自然张开手再捏合，不会误触重复点击 |

### 3. Meta Touch 手柄（左/右手通用）

| 操作 | 按键 |
| --- | --- |
| 瞄准与点击 / 拖动 | 射线 + 扳机键（Trigger） |
| 滑动翻页 / 列表滚动 | 摇杆（Thumbstick） |
| 切换暗色背景遮罩 | 按下摇杆（Thumbstick Click） |
| 重新居中（Recenter） | `A` 或 `X` |
| 返回 visionOS 主屏（Home） | `B` 或 `Y` |
| 安全退出应用 | 同时长按 `A + B` 或 `X + Y` 约 2 秒 |

### 4. 抬头注视菜单 & 电脑端强制退出

- **抬头注视菜单**（有效头部追踪下抬头看上方三个悬浮目标，移开视线即取消）：
  - 左侧目标注视 **1.2 秒**：重新居中（Recenter）
  - 中间目标注视 **1.2 秒**：返回主屏（Home）
  - 右侧目标注视 **2.0 秒**：退出应用（Exit）
- **Windows 一键退出脚本**：若需要从电脑端直接结束 VR 进程（保留应用数据），可运行：
  ```bat
  scripts\exit-quest-vr.cmd
  :: 如连接多台设备，可手动指定序列号：
  scripts\exit-quest-vr.cmd <device-serial>
  ```

---

## 快速安装与运行

### 1. 安装独立版 APK

从 [Releases](https://github.com/XiaoChen8371/iDroid-quest3-visionos/releases) 下载最新的 `quest-live.apk`，通过 ADB 安装到 Quest 3：

```sh
adb install -r quest-live.apk
```

### 2. 头显内一键部署 visionOS

1. 戴上 Quest 3，进入「应用库 → 未知来源」，打开 **iDroid VR**；
2. 首次启动会自动进入 **安装向导**（也可随时通过 `adb shell am start -n dev.visiondroid.vr/.SetupActivity` 打开）；
3. 检查可用存储空间（在线下载建议预留 ≥ 32 GB，本地 `.ipsw` 零拷贝安装建议预留 ≥ 20 GB），点击：
   - **一键在线下载并安装**：直接从 Apple 官方 CDN 断点续传下载所需分片并自动执行 `libfwprep.so` 解包配置；或
   - **选择本地 `.ipsw` 安装**：直接选取已拷贝到头显的 visionOS 27.2.1（`24N124`）`.ipsw` 文件零拷贝解包；
4. 部署完成后点击 **「启动 visionOS（沉浸模式）」**，之后每次打开应用都会直接脱离电脑启动。

### 3. 查看运行状态与调试

```sh
# 实时空间追踪与直戳/捏合交互状态
adb shell run-as dev.visiondroid.vr cat cache/xr-status.txt

# 独立启动 / 崩溃日志（也可在 SetupActivity 内直接查看）
adb shell run-as dev.visiondroid.vr ls -la files/visionos/logs/
```

字段含义与排查方式详见 [vr/tools/hand-input.md](vr/tools/hand-input.md)。

---

## 从源码构建与测试

### 环境要求

- Linux / WSL2 构建环境
- Android SDK（Platform 37 与 Build-Tools）与 Android NDK 29（`29.0.14206865`）
- OpenXR Android SDK（默认位于 `work/openxr/sdk`，可通过 `OPENXR_SDK` 环境变量指定）
- 支持 C++20 的主机编译器、JDK（`javac`/`java`）与 Go（用于构建/测试 `tools/fwprep`）

### 构建完整独立版 VR APK

```sh
# 构建 OpenXR VR 宿主 APK（若存在 build/android/ikernel 与 build/android/fwprep 会自动打入）
./scripts/build-vr-apk.sh

# 打包完整独立运行版（附带 ikernel、fwprep、gpu-host、reims-vgpu、Turnip 驱动与 reims-graphics.bundle）
STANDALONE_GPU_HOST=/path/to/gpu-host \
STANDALONE_VGPU_SO=/path/to/libreims_vgpu.so \
STANDALONE_VGPU_COMPILE=/path/to/reims-vgpu-compile \
STANDALONE_TURNIP_DIR=/path/to/turnip-libs \
STANDALONE_GPU_BUNDLE=/path/to/reims-graphics \
STANDALONE_GPU_BUNDLE_PLIST=work/src/reims-vgpu/guest/bundle/Info.plist \
./scripts/build-vr-apk.sh
```

如需构建 shell-UID 调试桥接工具：

```sh
./scripts/build-wifi-bridge.sh
```

### 运行单元测试

```sh
# 1. C++20 空间交互测试（近场直戳、双手多点、防重复点击、把手吸附、抬头菜单、凝视投影）
c++ -std=c++20 -O2 -Wall -Wextra -Werror vr/tools/test_spatial_input.cpp -o /tmp/test_spatial_input
/tmp/test_spatial_input

# 2. Java 固件向导单测（ZIP64 目录解析、32 MB 分片断点续传账本、fwprep 进度协议）
mkdir -p /tmp/vrtest
javac --release 8 -d /tmp/vrtest vr/src/dev/visiondroid/vr/VisionFirmware.java vr/tools/TestVisionFirmware.java
java -cp /tmp/vrtest dev.visiondroid.vr.TestVisionFirmware
```

---

## 主要目录说明（Quest 3 相关）

| 路径 | 说明 |
| --- | --- |
| `vr/jni/xr_host.cpp` | OpenXR 1.1 + Vulkan 渲染、彩色透视、非阻塞帧晋升、5 指多点输入、近场直戳与远场手势状态机 |
| `vr/jni/boot_state.h`, `handle_target.h` | 启动状态机、近场直戳引擎（`DirectPokeTracker`）、空间投影与窗口把手检测 |
| `vr/src/dev/visiondroid/vr/` | `VrActivity`、头显安装向导（`SetupActivity`、`VisionFirmware*`）、独立宿主与崩溃守护（`VrStandaloneHost`）、主机桥接（`VrHostLinks` / `VrAudioLink`）与启动画面 |
| `vr/tools/` | 空间输入文档（`hand-input.md`）、C++20 与 Java 单测（`test_spatial_input.cpp`、`TestVisionFirmware.java`）、头姿验证脚本（`verify_pose.py`）与 Wi-Fi 桥接（`wifi_bridge.cpp`） |
| `kernel/` | `ikernel` XNU 兼容层及 Quest 3 头姿共享页 / visionOS 守护进程适配 |
| `tools/fwprep/` | visionOS 固件解包、虚拟硬件服务与系统偏好配置 |
| `gpu/patches/` | 面向 Quest 3 Turnip 与 visionOS 渲染的 `metal2vulkan` / `reims-vgpu` 补丁 |
| `scripts/` | 独立 VR APK 打包脚本（`build-vr-apk.sh`）、Wi-Fi 桥接构建（`build-wifi-bridge.sh`）与退出脚本（`exit-quest-vr.cmd`） |

上游架构与通用文档仍保留在 [docs/architecture.md](docs/architecture.md)、[docs/building.md](docs/building.md)、[gpu/README.md](gpu/README.md) 与 [KNOWN-ISSUES.md](KNOWN-ISSUES.md)。

---

## 当前架构边界

- 6DoF 头姿已驱动 visionOS 内部 3D 场景产生真实的透视与运动视差，但当前 `RealitySimulation` 虚拟显示器底层仅输出单目单张合成帧（`guest_views=1`），尚未实现左右眼双目独立渲染或逐窗口 OpenXR 独立深度分层；
- 复杂第三方应用及部分系统金属/毛玻璃特效仍受限于 Turnip 驱动与 `reims-vgpu` 覆盖范围，个别场景仍可能出现性能波动或异常（异常退出时会自动尝试重启恢复，并在 `files/visionos/logs/last-crash-*.log` 留存日志）。

---

## 致谢与许可

- 本项目基于 [tiann/iDroid](https://github.com/tiann/iDroid)（`v0.11.0`）开发，并受益于 [reims-vgpu](https://github.com/steelbrain/reims-vgpu)、`metal2vulkan` 以及 Mesa Turnip 社区的工作。
- 遵循 **GNU General Public License v3.0 or later**（详见 [LICENSE](LICENSE)）；`gpu/patches/` 与 `tools/fwprep/aea/` 等第三方衍生文件保持各自原有开源许可证。
- 依据上游 [TRADEMARKS.md](TRADEMARKS.md)，本项目为独立修改版本，与上游 `tiann/iDroid`、Apple Inc. 或 Meta Platforms, Inc. 无官方隶属或背书关系。
