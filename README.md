# 云·燕云十六声 Steam Deck 兼容层补丁

## 目录

- [项目介绍](#项目介绍)
- [1. 故障分析](#1-故障分析)
  - [1.1 视频解码接口缺失](#11-视频解码接口缺失)
  - [1.2 视频呈现窗口异常](#12-视频呈现窗口异常)
- [2. 补丁实现](#2-补丁实现)
  - [2.1 DXVA2 与 VA-API 硬件解码](#21-dxva2-与-va-api-硬件解码)
  - [2.2 视频帧转换与独立呈现](#22-视频帧转换与独立呈现)
  - [2.3 视频尺寸与黑边处理](#23-视频尺寸与黑边处理)
  - [2.4 窗口生命周期管理](#24-窗口生命周期管理)
- [3. 运行环境](#3-运行环境)
- [4. 安装与配置](#4-安装与配置)
  - [4.1 安装 GE-Proton 11-13](#41-安装-ge-proton-11-13)
  - [4.2 安装补丁](#42-安装补丁)
  - [4.3 安装云游戏客户端](#43-安装云游戏客户端)
- [5. 文件结构与源码](#5-文件结构与源码)
  - [5.1 二进制文件部署位置](#51-二进制文件部署位置)
  - [5.2 源码目录](#52-源码目录)
- [6. 已知限制](#6-已知限制)
- [7. 免责声明](#7-免责声明)

## 项目介绍

本项目提供一个独立的 GE-Proton 兼容层版本 `GE-Proton11-13-dxva2`，用于修复网易官方 Windows 云游戏客户端 `yysls_cloud.exe` 在 Steam Deck（SteamOS）上运行时出现的白屏、黑屏及有声音无画面问题。

补丁基于 GE-Proton 11-13 修改，通过扩展 Wine 的 DXVA2 接口，将 Windows 侧的解码请求转换为 Steam Deck AMD GPU 支持的 VA-API 操作，并为解码后的视频帧建立独立的呈现路径。

项目采用独立兼容层副本的部署方式，不修改原版 GE-Proton 11-13，也不修改网易官方云游戏客户端。补丁的主要二进制文件为 `dxva2.dll` 和 `dxva2.so`。



> 目前只解决了《燕云十六声》云游戏客户端在 Steam Deck 原生 SteamOS 上的运行问题，没有刷入 Windows 或安装双系统。
>
> 我也尝试过适配米哈游的部分云游戏客户端，目前还没有找到可行的解决方案，启动时经常卡在显卡检测环节。
>
> 网易，什么时候能正式适配一下 Steam Deck 云游戏？（做梦妄想中）

## 1. 故障分析

### 1.1 视频解码接口缺失

在修改兼容层之前，已经尝试过多套现成的 Proton，包括 Steam 提供的 Proton Experimental 和较早版本的 GE-Proton。这些版本都能够启动云游戏客户端，音频连接正常，但视频区域仍然显示白屏或黑屏。此前也尝试通过设置 `PROTON_MEDIA_USE_GST=1` 切换媒体处理路径，但没有解决画面输出问题。

之后选择 GE-Proton 11-13 作为补丁基础。GE-Proton 11 系列调整了 Wine 的媒体播放组件，移除了原有的 `winegstreamer`，将本地媒体播放链路调整为 `Quartz → winedmo → FFmpeg`。这次调整涉及较多视频处理代码，因此也对该版本进行了测试。最终，补丁基于 GE-Proton 11-13 的 Wine 代码实现。

后续排查发现，云游戏 SDK 使用的硬件解码流程与上述本地媒体播放链路相互独立。SDK 初始化解码器时，会按照 CUDA、D3D11VA、DXVA2 的顺序检查并选择硬件解码接口，并不经过 Quartz 媒体播放链路。

Steam Deck 使用 AMD GPU，不支持 CUDA。当前环境中的 DXVK 3.1.1 尚未实现客户端所需的 `D3D11VideoDevice::CheckVideoDecoderFormat` 能力检查，因此客户端继续尝试使用 DXVA2。

GE-Proton 11-13 基于 Wine 11.0，其原有 DXVA2 实现缺少客户端初始化硬件解码器所需的接口能力：

- `GetDecoderDeviceGuids` 无法返回可用的解码设备 GUID，接口返回 `E_NOTIMPL`。
- 解码表面无法按照客户端要求正常创建。
- 解码器初始化失败，后续的视频数据无法进入正常解码流程。

这使得客户端虽然能够正常建立音频连接，却无法输出视频画面。

GE-Proton 11-14 和 11-15 同样没有包含本项目所需的 VA-API DXVA2 解码实现。因此，本项目选择在 GE-Proton 11-13 的基础上单独实现相关功能，并将补丁部署为独立兼容层副本。

### 1.2 视频呈现窗口异常

补齐 DXVA2 解码能力后，HEVC 视频流已经能够正常解码，解码结果也可以写入 D3D9 Surface，但画面仍然无法正常显示。

排查发现，云游戏 SDK 创建的视频 HWND 在当前 Wine 环境下没有正常映射为可见的 X11 窗口。SDK 原有的 D3D9 `StretchRect` 和 `Present` 调用虽然返回成功，但画面没有输出到实际显示区域。

尝试将视频呈现目标改为 Qt 主窗口后，问题仍然存在。由于 Qt 主窗口包含子窗口，Wine 的 `needs_offscreen_rendering` 判断会改变图形呈现路径，使 Vulkan SwapChain 被关联到一个 1×1 的空窗口。

因此，视频解码成功并不意味着画面能够正常显示。补丁需要分别处理解码接口和视频窗口呈现问题。

## 2. 补丁实现

### 2.1 DXVA2 与 VA-API 硬件解码

补丁通过 Windows 侧 DLL 与 Linux 侧 SO 协同实现 DXVA2 解码接口，将 Wine 接收到的 DXVA2 调用转换为 Linux VA-API 操作。

**Windows 侧：**`dxva2.dll`

负责接收云游戏 SDK 发起的 DXVA2 调用，并提供对应的接口实现，主要包括：

- `GetDecoderDeviceGuids`：查询可用的解码设备 GUID，提供 H.264 与 HEVC 解码设备标识。
- `GetDecoderRenderTargets`：提供 NV12 和 P010 解码表面格式。
- `GetDecoderConfigurations`：返回客户端所需的解码配置。
- `CreateSurface`：创建 D3D9 解码表面。
- `CreateVideoDecoder`：创建解码器，并将解码器参数传递至 Linux 侧。
- `Execute`：接收 DXVA2 解码参数，调用 Linux 侧解码接口，并将解码结果写入 D3D9 Surface。

**Linux 侧：**`dxva2.so`

负责调用 Steam Deck 的 VA-API 接口，使用 AMD `radeonsi` 驱动完成硬件解码，主要包括：

- 初始化 VA-API 设备与解码上下文。
- 创建 VA-API 解码配置、解码表面和上下文。
- 接收 Windows 侧传递的 HEVC 解码参数。
- 将 DXVA2 HEVC Picture Parameters、IQ Matrix 和 Slice Parameters 转换为 VA-API 对应的数据结构。
- 提交 HEVC Slice 数据，执行硬件解码。
- 同步解码结果，并获取 NV12 图像数据。
- 将 NV12 数据复制到对应的 D3D9 Surface。

对于无法通过 `vaDeriveImage` 获取的解码图像，补丁使用 `vaCreateImage` 和 `vaGetImage` 作为备用读取路径。

Windows 侧与 Linux 侧通过 Wine Unix Call 接口通信。Windows 程序仍然按照 DXVA2 API 发起调用，底层硬件解码由 Linux 侧完成。

当前验证的云游戏视频格式为 HEVC Main、8-bit NV12。虽然接口提供 H.264 与 HEVC 解码设备标识，当前实际完成硬件解码验证的是 HEVC 路径。

### 2.2 视频帧转换与独立呈现

为绕过 SDK 视频 HWND 在 Wine 环境下的窗口映射异常，补丁在 D3D9 视频呈现过程中增加独立的视频输出路径。

具体流程如下：

1. Hook SDK 使用的 D3D9 `StretchRect`、`Present` 和 `PresentEx` 调用。
2. 检测到 NV12 视频表面后，在 CPU 侧执行 NV12 到 BGRA 的颜色空间转换。
3. 将转换后的图像写入独立帧缓冲区，并通过事件通知呈现线程。
4. 呈现线程创建独立的 Win32 Popup 窗口，并初始化专用 D3D9 Device 和 SwapChain。
5. 将帧缓冲区中的 BGRA 图像复制到 SwapChain 后备缓冲区，调用 `Present` 输出画面。
6. 独立呈现路径完成画面输出后，SDK 原有的 `Present` 和 `PresentEx` 调用返回 `S_OK`，不再向不可见的视频窗口输出画面。

视频帧转换与窗口呈现由独立线程完成，避免在 SDK 原始视频处理调用栈中直接执行 `Present` 所造成的线程阻塞。

独立视频窗口由补丁创建，不设置父窗口或子窗口。窗口创建后，补丁通过 Wine 获取对应的 X11 Window ID，再由 Linux 侧 X11 接口管理窗口位置和显示层级。

窗口管理逻辑包括：

- 将视频窗口设置为 X11 `override-redirect` 窗口。
- 将窗口移动至屏幕原点。
- 根据 Qt 主窗口与视频窗口的层级关系调整显示顺序。
- 避免无条件将视频窗口置于 Steam 自身窗口之上。

### 2.3 视频尺寸与黑边处理

云端 HEVC 视频流可能包含编码对齐产生的额外行，解码表面的实际尺寸不一定等于有效视频画面的显示尺寸。例如，解码表面可能具有高于有效画面区域的高度。

补丁在视频呈现阶段按照有效画面区域进行图像转换和输出，避免将编码对齐产生的填充区域一并拉伸到屏幕，从而消除视频画面底部的黑边。

此外，D3D9 Surface 使用 `D3DLOCK_DISCARD` 后，补丁会初始化有效画面之外的填充区域，避免未初始化内存影响后续图像处理。

### 2.4 窗口生命周期管理

独立视频窗口在没有新视频帧到达时会保留最后一帧。为避免退出云游戏后窗口继续覆盖 SteamOS 桌面，补丁增加了基于视频帧接收时间的超时清理机制：

- 正常接收视频帧时，更新最后一帧接收时间。
- 短暂卡顿时，保留当前画面。
- 连续约 12 秒没有收到新帧时，关闭独立视频窗口并清理相关显示资源。

## 3. 运行环境

| 项目            | 配置                     |
| ------------- | ---------------------- |
| 设备            | Steam Deck             |
| 操作系统          | SteamOS                |
| 处理器架构         | x86_64                 |
| GPU           | AMD Van Gogh           |
| 屏幕分辨率         | 1280 × 800             |
| 云游戏客户端        | 网易官方 Windows 云游戏客户端    |
| 客户端程序         | `yysls_cloud.exe`      |
| 客户端版本         | 验证时为 MicroApp 1.4.4    |
| 兼容层           | GE-Proton 11-13        |
| Wine 基础版本     | Wine 11.0              |
| DXVK          | 3.1.1                  |
| 视频解码接口        | VA-API                 |
| AMD VA-API 驱动 | `radeonsi`             |
| 视频格式          | HEVC Main / 8-bit NV12 |

本补丁仅提供 `x86_64` 架构的二进制文件，针对 GE-Proton 11-13 对应的 Wine 源码构建，不保证兼容其他 Proton 或 GE-Proton 版本。

## 4. 安装与配置

### 4.1 安装 GE-Proton 11-13

在 Steam Deck 桌面模式下打开终端，创建兼容层目录并下载 GE-Proton 11-13：

```
mkdir -p ~/.local/share/Steam/compatibilitytools.d
cd ~/.local/share/Steam/compatibilitytools.d

curl -L -o GE-Proton11-13-x86_64.tar.gz \
  https://github.com/GloriousEggroll/proton-ge-custom/releases/download/GE-Proton11-13/GE-Proton11-13-x86_64.tar.gz

tar -xzf GE-Proton11-13-x86_64.tar.gz
```

### 4.2 安装补丁

将本仓库克隆或复制到 Steam Deck，在仓库根目录执行：

```
bash install.sh
```

安装脚本会执行以下操作：

1. 检查原版 GE-Proton 11-13，并创建独立副本 `GE-Proton11-13-dxva2`。如果副本已经存在，则不再复制整个兼容层，只更新补丁涉及的文件。
2. 将补丁提供的 `dxva2.dll` 和 `dxva2.so` 安装到对应的 Wine 运行时目录。
3. 将同一份 `dxva2.dll` 复制到该兼容层自带的默认 Prefix 模板目录 `files/share/default_pfx/drive_c/windows/system32/`，供后续创建的 Prefix 使用。

上述操作不会修改原版 GE-Proton 11-13，也不会改写已经生成的游戏 Prefix。

**注意事项：**

1. 副本中的 `version` 文件必须保持原始内容：
   ```
   1795402973 GE-Proton11-13
   ```

   不要在版本字符串中添加 `-dxva2` 后缀，否则可能导致 ProtonFixes 无法正常识别兼容层。
2. 安装完成后，完全退出并重新启动 Steam，使新的兼容工具出现在兼容性列表中。

### 4.3 安装云游戏客户端

完成 4.2 节的补丁安装并重新启动 Steam 后，即可在兼容性列表中选择 `GE-Proton11-13-dxva2`。

1. 打开[《燕云十六声》官方下载页](https://www.yysls.cn/download/)，下载**云游戏微端**，不要下载完整客户端。安装包文件名会随版本变化，通常包含 `micro_yysls` 和 `cloudgame`，扩展名为 `.exe`，一般保存在 `~/Downloads` 目录下。
2. 在 Steam 桌面客户端中选择“添加非 Steam 游戏”，将下载的安装包添加到 Steam 库。
3. 右键安装包，进入“属性 → 兼容性”，勾选“强制使用特定的 Steam Play 兼容工具”，选择 `GE-Proton11-13-dxva2`。启动选项保持为空。
4. 从 Steam 库启动安装包，按照安装程序提供的默认目录完成安装。客户端将安装到该快捷方式对应的虚拟 C 盘，安装目录为 `YanYunMicroApp`。安装完成后关闭安装程序。
5. 使用以下命令查找客户端主程序：
   ```
   find ~/.local/share/Steam/steamapps/compatdata -name yysls_cloud.exe
   ```

   每台设备的数字目录不同，查找结果通常类似：
   ```
   /home/deck/.local/share/Steam/steamapps/compatdata/<数字>/pfx/drive_c/YanYunMicroApp/yysls_cloud.exe
   ```
6. 再次选择“添加非 Steam 游戏”，将上一步找到的 `yysls_cloud.exe` 添加到 Steam 库。文件选择窗口中可以按 `Ctrl+H` 显示 `.local` 等隐藏目录。
7. 右键新添加的 `yysls_cloud.exe`，进入“属性 → 兼容性”，同样选择 `GE-Proton11-13-dxva2`。启动选项保持为空。

完成上述配置后，直接从 Steam 库启动 `yysls_cloud.exe` 即可运行云游戏客户端。安装包对应的快捷方式仅用于首次安装，后续无需再次启动。

## 5. 文件结构与源码

### 5.1 二进制文件部署位置

安装脚本将补丁文件部署至以下位置：

| 源文件              | 目标位置                                                         |
| ---------------- | ------------------------------------------------------------ |
| `dist/dxva2.dll` | `files/lib/wine/x86_64-windows/dxva2.dll`                    |
| `dist/dxva2.dll` | `files/share/default_pfx/drive_c/windows/system32/dxva2.dll` |
| `dist/dxva2.so`  | `files/lib/wine/x86_64-unix/dxva2.so`                        |

其中，`files/lib/wine/` 下的文件用于兼容层运行时加载；`files/share/default_pfx/` 下的 DLL 是默认 Prefix 模板中的文件副本，供新建 Prefix 使用。两处 DLL 均由安装脚本从 `dist/dxva2.dll` 复制，不是符号链接。

### 5.2 源码目录

`src/` 目录包含补丁涉及的 C 语言源码，基于 Wine 的 DXVA2 实现修改，主要包括：

- `dxva2.dll`：Windows 侧 DXVA2 接口实现。
- `dxva2.so`：Linux 侧 VA-API 解码实现及相关接口。

源码基于 Wine 项目修改，遵循 LGPL-2.1 协议。

如需自行编译，可将 `src/` 中对应源码合并至 GE-Proton 11-13 对应的 Wine 源码树中的 `dlls/dxva2/` 目录，再使用该版本对应的构建环境生成 Windows 和 Unix 侧二进制文件。

## 6. 已知限制

当前补丁已解决云游戏视频解码、画面输出及底部黑边问题，仍存在以下显示与交互限制：

- **客户端悬浮 UI：** 独立视频窗口覆盖 Qt 主窗口，客户端悬浮球和设置面板可能被遮挡。
- **动态分辨率：** 云端视频流可能在运行过程中改变解码尺寸，当前显示资源对分辨率变化的适配仍不完善。
- **Steam 虚拟键盘：** 虚拟键盘弹出时，Steam 窗口布局可能影响视频窗口的显示位置。
- **Steam Overlay 输入：** Overlay 可以正常显示，但触摸和手柄输入尚不能稳定路由至 Overlay。
- **客户端字体：** PC 客户端原有 UI 字体在 Steam Deck 屏幕上的显示尺寸偏小，尚未实现独立的字体缩放。

以上限制主要涉及客户端 UI、窗口管理和输入交互，不影响当前已验证的 DXVA2 硬件解码与视频输出路径。

## 7. 免责声明

本项目基于 Wine、GE-Proton 及相关开源组件开发，仅用于技术研究、兼容性适配与 Steam Deck 玩家交流。

本项目不包含网易官方客户端，不修改客户端认证、登录及游戏数据处理逻辑。使用者应自行遵守相关软件的用户协议及开源许可证要求。
