# iDroid Quest 3 visionOS

在 **Meta Quest 3**（Horizon OS）上原生运行未修改的 **visionOS** 系统——基于 [tiann/iDroid](https://github.com/tiann/iDroid)（`v0.11.0`）移植的独立 OpenXR + Vulkan 头显宿主与空间手势交互项目。

无需刷机，无需 Root，无需 CPU 仿真。

- **最新版本下载**：[GitHub Releases](https://github.com/XiaoChen8371/iDroid-quest3-visionos/releases)
- **手势与诊断文档**：[vr/tools/hand-input.md](vr/tools/hand-input.md)
- **上游项目**：[tiann/iDroid](https://github.com/tiann/iDroid)

> **重要声明**：本项目为实验性早期预览版本，**不包含任何 Apple 软件或固件**。用户需自行合法获取并部署 visionOS 固件至头显；Apple、visionOS、Meta、Quest 等商标归各自权利人所有。

---

## 项目特性

- **Quest 3 独立运行（Standalone）**：将 `ikernel`、`gpu-host`、`reims-vgpu`、`reims-vgpu-compile`、Turnip Freedreno Vulkan 驱动及 OpenXR Loader 打包进独立 VR APK（`dev.visiondroid.vr`）。固件完成一次部署后，可直接在头显内脱离电脑启动。
- **OpenXR + Vulkan 彩色透视合成**：原生运行于 Horizon OS VR 模式，支持彩色透视（`XR_FB_passthrough`）、启动画面与进度动画，并通过 `@idroid-display` 零拷贝接收 `AHardwareBuffer` 画面直接导入 Vulkan 渲染。
- **裸手空间交互 + Touch 手柄双模**：
  - 支持 OpenXR 光学手势追踪（`XR_FB_hand_tracking_aim` / `XR_EXT_hand_interaction`），与手柄绑定完全解耦；
  - 射线定位 + 捏合点击，捏合拖动时由手掌位移驱动平滑拖拽与滚动；
  - 支持窗口把手悬停吸附与松手防回弹（handle snap / release settling）；
  - **防重复点击保护**：追踪丢失后重新识别，若手指仍处于捏合状态不会误触发重复点击（需先张开手 ≥ 25 ms 再捏合）；
  - **双手防误触保护**：单手拖动期间，另一只已捏合的手不会意外抢夺拖动目标；
  - **抬头注视快捷菜单**：无需手柄或触发系统菜单即可安全重新居中、返回主屏或退出应用。
- **头显端系统桥接**：内置 `VrHostLinks`（Wi-Fi 信息/扫描、DNS、电池电量）与 `VrAudioLink`（低延迟扬声器音频），同 UID 通信，无需常驻 ADB。
- **visionOS 虚拟硬件与 Turnip GPU 适配**：
  - 内核新增头姿共享页（`kXrPosePage`）、visionOS 关键守护进程保护（`wakeboardd`、`polarisd`、`SurfBoard`、`userexperiencemanagerd`、`RealityLauncher`）与校验式 `--poke`；
  - `fwprep` 适配虚拟硬件启动服务、合并深度/模板纹理格式（`MTLPixelFormatDepth32Float_Stencil8`）以及 RealitySimulation / SurfBoard 默认配置；
  - 针对 Quest 3 Turnip 新增 `metal2vulkan` 与 `reims-vgpu` 补丁（分层颜色附件读取、tile dispatch、常量指针反射及未固定 Guest GPU 地址重映射）。

---

## 操作方式

### 1. 裸手追踪（推荐）

| 操作 | 动作 |
| --- | --- |
| 移动指针 | 抬手将射线指向画面目标 |
| 点击 | 拇指与食指轻捏并松开 |
| 拖动 / 滚动 | 捏住后移动手掌（间接空间操作） |
| 避免误触 | 追踪丢失重新识别或换手操作时，先自然张开手再捏合 |

### 2. Meta Touch 手柄（左/右手通用）

| 操作 | 按键 |
| --- | --- |
| 瞄准与点击/拖动 | 射线 + 扳机键（Trigger） |
| 滑动翻页 / 列表滚动 | 摇杆（Thumbstick） |
| 重新居中（Recenter） | `A` 或 `X` |
| 返回 visionOS 主屏（Home） | `B` 或 `Y` |
| 安全退出应用 | 同时长按 `A + B` 或 `X + Y` 约 2 秒 |

### 3. 抬头注视菜单 & 电脑端强制退出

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

### 1. 安装 APK

从 [Releases](https://github.com/XiaoChen8371/iDroid-quest3-visionos/releases) 下载最新的 `quest-live.apk`，通过 ADB 安装到 Quest 3：

```sh
adb install -r quest-live.apk
```

安装后可在头显「未知来源（Unknown Sources）」中看到应用（包名 `dev.visiondroid.vr`）。

### 2. 部署 visionOS 根文件系统

独立启动模式会检测应用私有目录下的 `files/visionos/root/sbin/launchd`：

- 需先使用 `tools/fwprep` 对合法获取的 visionOS IPSW 固件执行解包与预处理，再将预处理后的 rootfs 推送到头显应用的 `files/visionos/root/` 目录；
- 若尚未部署独立 rootfs，应用会自动回退到外部/PC 显示连接模式（监听 `@idroid-display`）。

### 3. 查看运行状态与调试

在头显运行期间，可通过 ADB 查看实时空间追踪与交互状态：

```sh
adb shell run-as dev.visiondroid.vr cat cache/xr-status.txt
```

字段含义与排查方式详见 [vr/tools/hand-input.md](vr/tools/hand-input.md)。

---

## 从源码构建与测试

### 环境要求

- Linux / WSL2 构建环境
- Android SDK（Platform 37 与 Build-Tools）与 Android NDK 29（`29.0.14206865`）
- OpenXR Android SDK（默认位于 `work/openxr/sdk`，可通过 `OPENXR_SDK` 环境变量指定）
- 支持 C++20 的主机编译器（用于运行空间交互单测）与 Go（用于构建/测试 `tools/fwprep`）

### 构建 VR APK

```sh
# 仅构建 OpenXR VR 宿主 APK（输出到 build/vr/visiondroid-vr.apk）
./scripts/build-vr-apk.sh

# 打包独立运行版（附带 ikernel、gpu-host、reims-vgpu 与 Turnip 驱动）
STANDALONE_GPU_HOST=/path/to/gpu-host \
STANDALONE_VGPU_SO=/path/to/libreims_vgpu.so \
STANDALONE_VGPU_COMPILE=/path/to/reims-vgpu-compile \
STANDALONE_TURNIP_DIR=/path/to/turnip-libs \
./scripts/build-vr-apk.sh
```

如需构建 shell-UID 调试桥接工具：

```sh
./scripts/build-wifi-bridge.sh
```

### 运行空间交互单元测试

```sh
c++ -std=c++20 -Wall -Wextra -Werror vr/tools/test_spatial_input.cpp -o /tmp/test_spatial_input
/tmp/test_spatial_input
```

---

## 主要目录说明（Quest 3 相关）

| 路径 | 说明 |
| --- | --- |
| `vr/jni/xr_host.cpp` | OpenXR 1.1 + Vulkan 渲染、彩色透视、手势/手柄追踪与空间交互状态机 |
| `vr/jni/boot_state.h`, `handle_target.h` | 启动状态解析、交互辅助与窗口把手检测 |
| `vr/src/dev/visiondroid/vr/` | `VrActivity`、独立启动管理（`VrStandaloneHost`）、主机桥接（`VrHostLinks` / `VrAudioLink`）与启动画面 |
| `vr/tools/` | 空间输入文档（`hand-input.md`）、单测（`test_spatial_input.cpp`）、头姿验证脚本（`verify_pose.py`）与 Wi-Fi 桥接（`wifi_bridge.cpp`） |
| `kernel/` | `ikernel` XNU 兼容层及 Quest 3 头姿共享页 / visionOS 守护进程适配 |
| `tools/fwprep/` | visionOS 固件解包、虚拟硬件服务与系统偏好配置 |
| `gpu/patches/` | 面向 Quest 3 Turnip 与 visionOS 渲染的 `metal2vulkan` / `reims-vgpu` 补丁 |
| `scripts/` | VR APK 打包脚本（`build-vr-apk.sh`）、Wi-Fi 桥接构建（`build-wifi-bridge.sh`）与退出脚本（`exit-quest-vr.cmd`） |

上游架构与通用文档仍保留在 [docs/architecture.md](docs/architecture.md)、[docs/building.md](docs/building.md)、[gpu/README.md](gpu/README.md) 与 [KNOWN-ISSUES.md](KNOWN-ISSUES.md)。

---

## 当前限制

- 当前交互为**单点间接空间操控**（射线定位 + 捏合后手掌拖动），尚未实现直接手指碰撞虚拟键盘或多窗口独立 3D 深度分层；
- 暂未内置一键下载/解压 visionOS IPSW 的头显端向导，固件准备仍需借助电脑端 `fwprep` 完成；
- 图形渲染与系统服务仍处于持续打磨阶段，部分应用和系统特效可能出现卡顿、花屏或闪退。

---

## 致谢与许可

- 本项目基于 [tiann/iDroid](https://github.com/tiann/iDroid)（`v0.11.0`）开发，并受益于 [reims-vgpu](https://github.com/steelbrain/reims-vgpu)、`metal2vulkan` 以及 Mesa Turnip 社区的工作。
- 遵循 **GNU General Public License v3.0 or later**（详见 [LICENSE](LICENSE)）；`gpu/patches/` 与 `tools/fwprep/aea/` 等第三方衍生文件保持各自原有开源许可证。
- 依据上游 [TRADEMARKS.md](TRADEMARKS.md)，本项目为独立修改版本，与上游 `tiann/iDroid`、Apple Inc. 或 Meta Platforms, Inc. 无官方隶属或背书关系。
