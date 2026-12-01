# 云·燕云十六声，Steam Deck 兼容层

GE-Proton 11-13 的一份单独副本，只换了 DXVA2 的两个文件。游戏客户端自己安装，这个仓库不带游戏。

在 Steam Deck 上用官方 Windows 云游戏客户端时，原版 Proton 解不了它的 HEVC，声音有、画面没有。换上这两个文件之后：

- 画面能出来
- 底部对齐产生的黑边被裁掉
- 在游戏里退出、云端不再送帧之后，全屏窗口大约 12 秒后自己关掉

二进制是对着 GE-Proton 11-13（Wine 11.0）编的。不要放进别的 Proton 版本。

## 安装

1. 用 ProtonUp-Qt，或从 [GE-Proton 11-13](https://github.com/GloriousEggroll/proton-ge-custom/releases) 装好 GE-Proton 11-13。
2. 把本目录拷到掌机上，执行 `bash install.sh`。脚本会复制一份兼容工具到 `~/.local/share/Steam/compatibilitytools.d/GE-Proton11-13-dxva2`，再放入下面两个文件，不改你原来的 GE-Proton。
3. 完全退出 Steam 再打开。给云燕云的非 Steam 快捷方式强制使用 **GE-Proton11-13-dxva2**。

| 文件 | 放在兼容工具里的位置 |
| --- | --- |
| `dist/dxva2.dll` | `files/lib/wine/x86_64-windows/dxva2.dll`，以及 `files/share/default_pfx/drive_c/windows/system32/dxva2.dll` |
| `dist/dxva2.so` | `files/lib/wine/x86_64-unix/dxva2.so` |

`dxva2.dll` 是 Windows 侧，负责 DXVA2 解码，并把画面画到自己的全屏窗口上。`dxva2.so` 是 Unix 侧，通过 VA-API 使用 Steam Deck 的 AMD 显卡解码。

## 源码

`src/` 是这两个文件的源码，基于 Wine 的 dxva2，按 LGPL-2.1 发布。版权声明在各文件开头。要重编的话，把 `src/` 换进 GE-Proton 11-13 对应的 Wine 源码树 `dlls/dxva2/`，编出 `dxva2.dll` 和 `dxva2.so`。
