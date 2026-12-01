#!/usr/bin/env bash
# Drop the patched dxva2 into a private copy of GE-Proton 11-13.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")" && pwd)
BASE=${STEAM_COMPAT_DIR:-"$HOME/.local/share/Steam/compatibilitytools.d"}
DEST="$BASE/GE-Proton11-13-dxva2"

if [ ! -d "$DEST/files/lib/wine/x86_64-windows" ]; then
    src=""
    for dir in "$BASE"/GE-Proton11-13*; do
        [ -d "$dir" ] || continue
        case "$dir" in
            *dxva2*) continue ;;
        esac
        if [ -f "$dir/files/lib/wine/x86_64-windows/dxva2.dll" ]; then
            src=$dir
            break
        fi
    done
    if [ -z "$src" ]; then
        echo "先安装 GE-Proton 11-13，再运行这个脚本。"
        exit 1
    fi
    echo "复制 $src"
    cp -a "$src" "$DEST"
fi

cp -a "$ROOT/compatibilitytool.vdf" "$DEST/compatibilitytool.vdf"
install -m 0644 "$ROOT/dist/dxva2.dll" "$DEST/files/lib/wine/x86_64-windows/dxva2.dll"
install -m 0644 "$ROOT/dist/dxva2.dll" "$DEST/files/share/default_pfx/drive_c/windows/system32/dxva2.dll"
mkdir -p "$DEST/files/lib/wine/x86_64-unix"
install -m 0755 "$ROOT/dist/dxva2.so" "$DEST/files/lib/wine/x86_64-unix/dxva2.so"

echo "已装到 $DEST"
echo "完全退出 Steam 再打开，在云燕云的兼容性里选择 GE-Proton11-13-dxva2。"
