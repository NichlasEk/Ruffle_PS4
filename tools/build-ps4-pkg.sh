#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo_dir="$(cd -- "$script_dir/.." && pwd)"

export OO_PS4_TOOLCHAIN="${OO_PS4_TOOLCHAIN:-/opt/openorbis/OpenOrbis/PS4Toolchain}"
export DOTNET_BUNDLE_EXTRACT_BASE_DIR="$repo_dir/build-ps4/.dotnet_extract"
mkdir -p "$DOTNET_BUNDLE_EXTRACT_BASE_DIR"

PKGTOOL="$OO_PS4_TOOLCHAIN/bin/linux/PkgTool.Core"
CREATE_GP4="$OO_PS4_TOOLCHAIN/bin/linux/create-gp4"
SAMPLE_DIR="$OO_PS4_TOOLCHAIN/samples/graphics"

TITLE="Ruffle Flash Player (PS4)"
VERSION="01.00"
TITLE_ID="RUFL00001"
CONTENT_ID="IV0000-${TITLE_ID}_00-RUFFLEFLASHPS401"

EBOOT="$repo_dir/build-ps4/runtime/eboot.bin"
if [[ ! -f "$EBOOT" ]]; then
    echo "ERROR: $EBOOT not found. Run ./tools/build-ps4.sh first." >&2
    exit 1
fi

STAGE="$repo_dir/build-ps4/pkg"
rm -rf "$STAGE"
mkdir -p "$STAGE/sce_sys/about" "$STAGE/sce_module"

cp "$EBOOT" "$STAGE/eboot.bin"
cp "$SAMPLE_DIR/sce_module/libc.prx" "$STAGE/sce_module/libc.prx"
cp "$SAMPLE_DIR/sce_module/libSceFios2.prx" "$STAGE/sce_module/libSceFios2.prx"
cp "$SAMPLE_DIR/sce_sys/about/right.sprx" "$STAGE/sce_sys/about/right.sprx"
if [[ -f "$repo_dir/assets/icon0.png" ]]; then
    cp "$repo_dir/assets/icon0.png" "$STAGE/sce_sys/icon0.png"
else
    cp "$SAMPLE_DIR/sce_sys/icon0.png" "$STAGE/sce_sys/icon0.png"
fi

GP4_FILES="eboot.bin sce_sys/about/right.sprx sce_sys/param.sfo sce_sys/icon0.png sce_module/libc.prx sce_module/libSceFios2.prx"

SFO="$STAGE/sce_sys/param.sfo"
"$PKGTOOL" sfo_new "$SFO"
"$PKGTOOL" sfo_setentry "$SFO" APP_TYPE --type Integer --maxsize 4 --value 1
"$PKGTOOL" sfo_setentry "$SFO" APP_VER --type Utf8 --maxsize 8 --value "$VERSION"
"$PKGTOOL" sfo_setentry "$SFO" ATTRIBUTE --type Integer --maxsize 4 --value 0
"$PKGTOOL" sfo_setentry "$SFO" CATEGORY --type Utf8 --maxsize 4 --value "gd"
"$PKGTOOL" sfo_setentry "$SFO" CONTENT_ID --type Utf8 --maxsize 48 --value "$CONTENT_ID"
"$PKGTOOL" sfo_setentry "$SFO" DOWNLOAD_DATA_SIZE --type Integer --maxsize 4 --value 0
"$PKGTOOL" sfo_setentry "$SFO" SYSTEM_VER --type Integer --maxsize 4 --value 0
"$PKGTOOL" sfo_setentry "$SFO" TITLE --type Utf8 --maxsize 128 --value "$TITLE"
"$PKGTOOL" sfo_setentry "$SFO" TITLE_ID --type Utf8 --maxsize 12 --value "$TITLE_ID"
"$PKGTOOL" sfo_setentry "$SFO" VERSION --type Utf8 --maxsize 8 --value "$VERSION"

(
    cd "$STAGE"
    "$CREATE_GP4" -out pkg.gp4 --content-id="$CONTENT_ID" \
        --files "$GP4_FILES"
    "$PKGTOOL" pkg_build pkg.gp4 .
    "$PKGTOOL" pkg_validate "${CONTENT_ID}.pkg"
)

ls -lh "$STAGE/${CONTENT_ID}.pkg"
sha256sum "$STAGE/${CONTENT_ID}.pkg"
