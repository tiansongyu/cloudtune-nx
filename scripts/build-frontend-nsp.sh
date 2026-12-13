#!/usr/bin/env bash
# Build CloudTune NX Switch Home Menu NRO Forwarder (ExeFS/RomFS/Control + installable NSP).
# Usage:
#   scripts/build-frontend-nsp.sh [--keys /path/to/prod.keys] [--out dist/CloudTune-Forwarder.nsp]
set -euo pipefail

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$repo_root"

keys_path="${SWITCH_PROD_KEYS:-}"
out_nsp=""
title_id="${CLOUDTUNE_FORWARDER_TITLE_ID:-014E434D00000000}"
target_nro="${CLOUDTUNE_FORWARDER_TARGET_NRO:-sdmc:/switch/CloudTune/CloudTune.nro}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        -k|--keys) keys_path="${2:-}"; shift 2 ;;
        -o|--out) out_nsp="${2:-}"; shift 2 ;;
        --title-id) title_id="${2:-}"; shift 2 ;;
        --target-nro) target_nro="${2:-}"; shift 2 ;;
        -h|--help)
            sed -n '2,4p' "$0"
            exit 0 ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
done

version="$(python3 -c 'import pathlib, re; print(re.search(r"project\(CloudTuneNX\s+VERSION\s+(\d+\.\d+\.\d+)\b", pathlib.Path("CMakeLists.txt").read_text()).group(1))')"
if [[ -z "$out_nsp" ]]; then
    out_nsp="$repo_root/dist/CloudTune-Forwarder-${version}.nsp"
fi

# Resolve Docker toolchain image (prefer local cloudtune-nx or netease-switch image).
image="${CLOUDTUNE_IMAGE:-}"
if [[ -z "$image" ]]; then
    for candidate in cloudtune-nx/toolchain:local netease-switch/toolchain:local; do
        if docker image inspect "$candidate" >/dev/null 2>&1; then
            image="$candidate"
            break
        fi
    done
fi
if [[ -z "$image" ]]; then
    image="cloudtune-nx/toolchain:local"
    docker build -f "$repo_root/docker/Dockerfile" -t "$image" "$repo_root/docker"
fi

forwarder_dir="$repo_root/build/forwarder"
mkdir -p "$forwarder_dir" "$repo_root/dist"

echo "[1/3] Compiling Switch NRO Forwarder (TitleID=${title_id}, version=${version})..."
docker run --rm --user "$(id -u):$(id -g)" \
    -v "$repo_root:/workspace" -w /workspace \
    "$image" make -C forwarder \
    OUTPUT_DIR="/workspace/build/forwarder" \
    APP_VERSION="$version" \
    APP_TITLEID="$title_id" \
    TARGET_NRO="$target_nro"

# Verify staged binaries before invoking hacBrewPack.
echo "[2/3] Verifying compiled Forwarder NSO, NPDM, NACP, Icon, and RomFS..."
python3 - "$forwarder_dir" "$target_nro" <<'PY'
import pathlib, struct, sys

root = pathlib.Path(sys.argv[1])
expected_nro = sys.argv[2]
stage = root / "stage"

nso = (stage / "exefs/main").read_bytes()
assert nso[:4] == b"NSO0", f"Invalid NSO magic: {nso[:4]!r}"
npdm = (stage / "exefs/main.npdm").read_bytes()
assert npdm[:4] == b"META", f"Invalid NPDM magic: {npdm[:4]!r}"
pfs0 = (root / "exefs.nsp").read_bytes()
assert pfs0[:4] == b"PFS0", f"Invalid ExeFS PFS0 magic: {pfs0[:4]!r}"
nacp = (stage / "control/control.nacp").read_bytes()
assert len(nacp) == 0x4000, f"Invalid NACP size: {len(nacp)}"
icon = (stage / "control/icon_AmericanEnglish.dat").read_bytes()
assert icon[:2] == b"\xff\xd8" and b"\xff\xc0" in icon and b"\xff\xc2" not in icon, "Icon must be baseline JPEG"
nro_path = (stage / "romfs/nextNroPath").read_text(encoding="utf-8")
assert nro_path == expected_nro, f"Unexpected nextNroPath: {nro_path!r}"
print(f"Verified forwarder stage: NSO={len(nso)}B, NPDM={len(npdm)}B, NACP={len(nacp)}B, target={nro_path}")
PY

# Locate hacbrewpack binary.
hacbrewpack_bin=""
if command -v hacbrewpack >/dev/null 2>&1; then
    hacbrewpack_bin="$(command -v hacbrewpack)"
elif [[ -x "$repo_root/.deps/hacbrewpack/hacbrewpack" ]]; then
    hacbrewpack_bin="$repo_root/.deps/hacbrewpack/hacbrewpack"
else
    cached_pkg="$(find "${HOME}/.cache" -maxdepth 3 -name 'hacBrewPack-*.pkg.tar.zst' 2>/dev/null | head -n 1 || true)"
    if [[ -n "$cached_pkg" && -f "$cached_pkg" ]]; then
        mkdir -p "$repo_root/.deps/hacbrewpack"
        tmp_extract="$(mktemp -d)"
        trap 'rm -rf "$tmp_extract"' EXIT
        tar --zstd -xf "$cached_pkg" -C "$tmp_extract"
        found_bin="$(find "$tmp_extract" -type f -name hacbrewpack | head -n 1 || true)"
        if [[ -n "$found_bin" ]]; then
            cp "$found_bin" "$repo_root/.deps/hacbrewpack/hacbrewpack"
            chmod +x "$repo_root/.deps/hacbrewpack/hacbrewpack"
            hacbrewpack_bin="$repo_root/.deps/hacbrewpack/hacbrewpack"
        fi
    fi
fi

# Auto-detect prod.keys in standard locations if not explicitly passed.
if [[ -z "$keys_path" ]]; then
    for candidate in \
        "$repo_root/prod.keys" \
        "$HOME/.switch/prod.keys" \
        "$HOME/.local/share/eden/keys/prod.keys" \
        "$HOME/.local/share/yuzu/keys/prod.keys" \
        "$HOME/.local/share/ryujinx/system/prod.keys"; do
        if [[ -f "$candidate" ]]; then
            keys_path="$candidate"
            break
        fi
    done
fi

if [[ -z "$keys_path" || ! -f "$keys_path" ]]; then
    echo ""
    echo "[3/3] Forwarder stage is READY in: $forwarder_dir/stage/"
    echo "      ExeFS PFS0 ready in:         $forwarder_dir/exefs.nsp"
    echo "      hacBrewPack tool:            ${hacbrewpack_bin:-NOT FOUND}"
    echo ""
    echo "NOTE: Nintendo Switch prod.keys is required by hacBrewPack to encrypt NCA headers"
    echo "      into an installable Home Menu .nsp."
    echo "      Once you place prod.keys on disk, run:"
    echo "        bash scripts/build-frontend-nsp.sh --keys /path/to/prod.keys"
    exit 0
fi

if [[ -z "$hacbrewpack_bin" ]]; then
    echo "ERROR: hacbrewpack binary not found. Install hacBrewPack into PATH or .deps/hacbrewpack/hacbrewpack." >&2
    exit 1
fi

echo "[3/3] Packing installable Home Menu NSP with hacBrewPack..."
work_dir="$forwarder_dir/hacbrewpack-work"
rm -rf "$work_dir"
mkdir -p "$work_dir/nsp" "$work_dir/nca" "$work_dir/tmp" "$work_dir/backup"

"$hacbrewpack_bin" \
    -k "$keys_path" \
    --titleid "$title_id" \
    --titlename "CloudTune NX" \
    --titlepublisher "CloudTune NX contributors" \
    --exefsdir "$forwarder_dir/stage/exefs" \
    --romfsdir "$forwarder_dir/stage/romfs" \
    --controldir "$forwarder_dir/stage/control" \
    --nspdir "$work_dir/nsp" \
    --ncadir "$work_dir/nca" \
    --tempdir "$work_dir/tmp" \
    --backupdir "$work_dir/backup" \
    --nologo \
    --nostartupuser \
    --nopatchnacplogo

built_nsp="$(find "$work_dir/nsp" -maxdepth 1 -name '*.nsp' | head -n 1)"
if [[ -z "$built_nsp" || ! -f "$built_nsp" ]]; then
    echo "ERROR: hacBrewPack did not produce an .nsp file" >&2
    exit 1
fi

python3 - "$built_nsp" <<'PY'
import pathlib, sys
data = pathlib.Path(sys.argv[1]).read_bytes()
assert data[:4] == b"PFS0", f"Invalid NSP PFS0 header: {data[:4]!r}"
assert len(data) > 4096, f"NSP suspiciously small: {len(data)}"
print(f"Verified installable NSP: {len(data)} bytes (PFS0 header OK)")
PY

cp "$built_nsp" "$out_nsp"
sha256sum "$out_nsp"
echo "Built installable Frontend Forwarder NSP: $out_nsp"
