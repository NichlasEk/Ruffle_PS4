#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo_dir="$(cd -- "$script_dir/.." && pwd)"

PS4_IP="${PS4_IP:-192.168.32.242}"
PS4_PORT="${PS4_PORT:-2121}"
PKG="$repo_dir/build-ps4/pkg/IV0000-RUFL00001_00-RUFFLEFLASHPS401.pkg"

curl -sf --connect-timeout 5 "ftp://${PS4_IP}:${PS4_PORT}/" >/dev/null || {
    echo "ERROR: Cannot reach PS4 GoldHEN FTP at ftp://${PS4_IP}:${PS4_PORT}/" >&2
    exit 1
}

echo "[deploy] Uploading $(basename "$PKG") ($(du -h "$PKG" | cut -f1)) -> /data/pkg/ ..."
curl -sS --ftp-create-dirs -T "$PKG" "ftp://${PS4_IP}:${PS4_PORT}/data/pkg/$(basename "$PKG")"
echo "[deploy] Done! Install via GoldHEN Package Installer!"
