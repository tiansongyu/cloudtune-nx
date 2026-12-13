#!/usr/bin/env bash
# Atomically publish a verified CloudTune NX OTA release to GitHub Releases and/or Aliyun HTTPS.
# Usage:
#   scripts/publish-ota.sh [--target github|aliyun|both] [--repo OWNER/REPO] [--tag vX.Y.Z]
#                          [--build N] [--notes "..."] [--notes-file FILE] [--host aliyun] [--dry-run]
set -euo pipefail

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$repo_root"

target="${OTA_TARGET:-both}"
gh_repo="${OTA_GITHUB_REPO:-tiansongyu/cloudtune-nx}"
gh_tag=""
ssh_host="${OTA_SSH_HOST:-aliyun}"
remote_root="${OTA_REMOTE_ROOT:-/var/www/cloudtune-ota}"
base_url="${OTA_BASE_URL:-https://8.138.199.108/cloudtune-ota}"
build_num="${CLOUDTUNE_OTA_BUILD:-1}"
notes=""
notes_file=""
dry_run=0
switch_build="${SWITCH_BUILD_DIR:-build/switch}"
overlay_build="${OVERLAY_BUILD_DIR:-build/overlay}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --target) target="${2:-}"; shift 2 ;;
        --repo) gh_repo="${2:-}"; shift 2 ;;
        --tag) gh_tag="${2:-}"; shift 2 ;;
        --build) build_num="${2:-}"; shift 2 ;;
        --notes) notes="${2:-}"; shift 2 ;;
        --notes-file) notes_file="${2:-}"; shift 2 ;;
        --host) ssh_host="${2:-}"; shift 2 ;;
        --base-url) base_url="${2:-}"; shift 2 ;;
        --dry-run) dry_run=1; shift ;;
        -h|--help) sed -n '2,5p' "$0"; exit 0 ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
done

case "$target" in
    github|aliyun|both) ;;
    *) echo "Invalid --target: $target (expected github, aliyun, or both)" >&2; exit 2 ;;
esac
[[ "$build_num" =~ ^[1-9][0-9]*$ ]] || { echo "Invalid --build number: $build_num" >&2; exit 2; }
base_url="${base_url%/}"

version="$(python3 -c 'import pathlib, re; print(re.search(r"project\(CloudTuneNX\s+VERSION\s+(\d+\.\d+\.\d+)\b", pathlib.Path("CMakeLists.txt").read_text()).group(1))')"
release_id="${version}-b${build_num}"
if [[ -z "$gh_tag" ]]; then
    if [[ "$build_num" == "1" ]]; then
        gh_tag="v${version}"
    else
        gh_tag="v${release_id}"
    fi
fi
if [[ -z "$notes_file" && -f "$repo_root/docs/releases/v${version}.md" ]]; then
    notes_file="$repo_root/docs/releases/v${version}.md"
fi

nro="$repo_root/$switch_build/CloudTune.nro"
bg_nsp="$repo_root/$switch_build/background/cloudtune-background.nsp"
ovl="$repo_root/$overlay_build/CloudTune.ovl"
toolbox="$repo_root/background/toolbox.json"
cacert="$repo_root/resources/certs/cacert.pem"
forwarder_nsp="$repo_root/dist/CloudTune-Forwarder-${version}.nsp"

for f in "$nro" "$bg_nsp" "$ovl" "$toolbox" "$cacert"; do
    [[ -f "$f" ]] || { echo "Missing required OTA input: $f" >&2; exit 1; }
done

tmp_stage="$(mktemp -d)"
trap 'rm -rf "$tmp_stage"' EXIT

echo "[1/4] Staging and validating OTA release ${release_id} (target=${target}, tag=${gh_tag})..."
python3 - "$tmp_stage" "$version" "$build_num" "$release_id" "$base_url" "$gh_repo" "$gh_tag" "$notes" \
    "$nro" "$bg_nsp" "$ovl" "$toolbox" "$cacert" "$forwarder_nsp" <<'PY'
import datetime, hashlib, html, json, pathlib, shutil, struct, sys, zipfile

stage = pathlib.Path(sys.argv[1])
version = sys.argv[2]
build_num = int(sys.argv[3])
release_id = sys.argv[4]
aliyun_base_url = sys.argv[5]
gh_repo = sys.argv[6]
gh_tag = sys.argv[7]
notes = sys.argv[8] or f"CloudTune NX {version} (build {build_num})"
nro, bg_nsp, ovl, toolbox, cacert, forwarder_nsp = [pathlib.Path(p) for p in sys.argv[9:15]]

def sha256(p: pathlib.Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()

# Validate binary headers and privacy invariants before staging.
nro_bytes = nro.read_bytes()
assert nro_bytes[0x10:0x14] == b"NRO0", "CloudTune.nro has invalid NRO0 magic"
assert struct.unpack_from("<I", nro_bytes, 0x18)[0] <= len(nro_bytes), "CloudTune.nro size mismatch"
for forbidden in (b"personal/panorama", b"personal/1.jpg", b"OUR MOMENTS"):
    assert forbidden not in nro_bytes, f"CloudTune.nro unexpectedly contains forbidden marker: {forbidden!r}"

ovl_hdr = ovl.read_bytes()[:0x80]
assert ovl_hdr[0x10:0x14] == b"NRO0", "CloudTune.ovl has invalid NRO0 magic"
assert struct.unpack_from("<I", ovl_hdr, 0x18)[0] <= ovl.stat().st_size, "CloudTune.ovl size mismatch"

assert bg_nsp.read_bytes()[:4] == b"PFS0", "cloudtune-background.nsp has invalid PFS0 magic"
tb_obj = json.loads(toolbox.read_text(encoding="utf-8"))
assert tb_obj.get("tid") == "42000000004E434D", f"Unexpected toolbox tid: {tb_obj}"
ca_text = cacert.read_text(encoding="utf-8", errors="replace")
assert "ISRG Root X1" in ca_text and "-----BEGIN CERTIFICATE-----" in ca_text, "cacert.pem missing ISRG Root X1"

rel_dir = stage / release_id
rel_dir.mkdir(parents=True)

specs = [
    ("app", "CloudTune.nro", "switch/CloudTune/CloudTune.nro", nro, True, False),
    ("background", "exefs.nsp", "atmosphere/contents/42000000004E434D/exefs.nsp", bg_nsp, False, True),
    ("overlay", "CloudTune.ovl", "switch/.overlays/CloudTune.ovl", ovl, False, False),
    ("toolbox", "toolbox.json", "atmosphere/contents/42000000004E434D/toolbox.json", toolbox, False, False),
    ("cacert", "cacert.pem", "config/netease-switch/cacert.pem", cacert, False, False),
]

copied = []
sums = []
for aid, fname, sd_path, src, relaunch, reboot in specs:
    dst = rel_dir / fname
    shutil.copyfile(src, dst)
    digest = sha256(dst)
    size = dst.stat().st_size
    sums.append(f"{digest}  {fname}")
    copied.append((aid, fname, sd_path, digest, size, relaunch, reboot))

if forwarder_nsp.is_file():
    fwd_dst = rel_dir / forwarder_nsp.name
    shutil.copyfile(forwarder_nsp, fwd_dst)
    sums.append(f"{sha256(fwd_dst)}  {forwarder_nsp.name}")

# Build a ready-to-extract Switch SD card ZIP containing the exact SD layout.
sd_zip_name = f"CloudTuneNX-{version}-sd.zip" if build_num == 1 else f"CloudTuneNX-{release_id}-sd.zip"
sd_zip_path = rel_dir / sd_zip_name
with zipfile.ZipFile(sd_zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
    seen_dirs = set()
    for aid, fname, sd_path, _, _, _, _ in copied:
        parts = pathlib.PurePosixPath(sd_path).parts[:-1]
        cur = ""
        for part in parts:
            cur = f"{cur}{part}/"
            if cur not in seen_dirs:
                seen_dirs.add(cur)
                zf.writestr(cur, b"")
        zf.write(rel_dir / fname, arcname=sd_path)
sd_zip_sha = sha256(sd_zip_path)
sd_zip_size = sd_zip_path.stat().st_size
sums.append(f"{sd_zip_sha}  {sd_zip_name}")
(stage / "sd_zip_name.txt").write_text(sd_zip_name, encoding="utf-8")
(stage / "sd_zip_size.txt").write_text(str(sd_zip_size), encoding="utf-8")
(stage / "sd_zip_sha256.txt").write_text(sd_zip_sha, encoding="utf-8")

(rel_dir / "SHA256SUMS").write_text("\n".join(sums) + "\n", encoding="utf-8")

published_utc = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

def build_manifest(artifact_prefix: str) -> dict:
    artifacts = []
    for aid, fname, sd_path, digest, size, relaunch, reboot in copied:
        entry = {
            "id": aid,
            "path": sd_path,
            "url": f"{artifact_prefix}/{fname}",
            "sha256": digest,
            "bytes": size,
        }
        if relaunch:
            entry["relaunch"] = True
        if reboot:
            entry["reboot_required"] = True
        artifacts.append(entry)
    manifest = {
        "schema_version": 1,
        "channel": "stable",
        "version": version,
        "build": build_num,
        "published_utc": published_utc,
        "min_version": "0.1.0",
        "notes": notes,
        "sd_zip_url": f"{artifact_prefix}/{sd_zip_name}",
        "sd_zip_sha256": sd_zip_sha,
        "sd_zip_bytes": sd_zip_size,
        "artifacts": artifacts,
    }
    if forwarder_nsp.is_file():
        manifest["forwarder_nsp_url"] = f"{artifact_prefix}/{forwarder_nsp.name}"
    return manifest

aliyun_prefix = f"{aliyun_base_url}/releases/{release_id}"
aliyun_manifest = build_manifest(aliyun_prefix)
(stage / "aliyun-latest.json").write_text(json.dumps(aliyun_manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
(rel_dir / "manifest.json").write_text(json.dumps(aliyun_manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

def fmt_size(n: int) -> str:
    for unit in ("B", "KB", "MB", "GB"):
        if n < 1024 or unit == "GB":
            return f"{n:.2f} {unit}" if unit != "B" else f"{n} B"
        n /= 1024.0
    return f"{n} B"

rows_html = []
for a in aliyun_manifest["artifacts"]:
    fname = a["url"].rsplit("/", 1)[-1]
    rows_html.append(
        f'<tr><td><a href="{html.escape(a["url"])}">{html.escape(fname)}</a></td>'
        f'<td><code>{html.escape(a["path"])}</code></td>'
        f'<td>{fmt_size(a["bytes"])}</td>'
        f'<td><code>{a["sha256"][:16]}…</code></td></tr>'
    )

fwd_block = ""
if forwarder_nsp.is_file():
    fwd_url = f"{aliyun_prefix}/{forwarder_nsp.name}"
    fwd_block = (
        f'<a class="btn ghost" href="{html.escape(fwd_url)}">'
        f'下载桌面快捷方式 NSP · {fmt_size(forwarder_nsp.stat().st_size)}</a>'
    )
else:
    fwd_block = (
        f'<p class="note">GitHub Releases 合集包：'
        f'<a href="https://github.com/{html.escape(gh_repo)}/releases/tag/{html.escape(gh_tag)}">'
        f'github.com/{html.escape(gh_repo)}/releases/tag/{html.escape(gh_tag)}</a></p>'
    )

index_html = f"""<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>CloudTune NX {html.escape(version)} · Switch OTA 下载中心</title>
<style>
  :root {{
    color-scheme: dark;
    --bg: #070709; --surface: #121216; --surface-hi: #1b1b21;
    --hairline: rgba(255, 255, 255, 0.08); --hairline-hi: rgba(255, 255, 255, 0.16);
    --ink: #f5f5f7; --muted: #9898a2; --subtle: #686872;
    --accent: #fa2d48; --accent-hi: #ff4d64; --mint: #32d74b;
  }}
  * {{ box-sizing: border-box; }}
  body {{
    margin: 0; background: var(--bg); color: var(--ink);
    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Display", "Segoe UI", system-ui, sans-serif;
    -webkit-font-smoothing: antialiased;
  }}
  .ambient {{
    position: fixed; inset: 0; pointer-events: none; z-index: 0;
    background:
      radial-gradient(640px 420px at 50% -8%, rgba(250, 45, 72, 0.16), transparent 70%),
      radial-gradient(520px 360px at 85% 15%, rgba(255, 255, 255, 0.04), transparent 72%);
  }}
  main {{ position: relative; z-index: 1; max-width: 900px; margin: 0 auto; padding: 72px 24px 88px; }}
  .hero {{ text-align: center; margin-bottom: 56px; }}
  .badge {{
    display: inline-flex; align-items: center; gap: 8px; padding: 6px 14px; border-radius: 999px;
    background: var(--surface); border: 1px solid var(--hairline);
    color: var(--muted); font-size: 13px; letter-spacing: 0.02em; margin-bottom: 20px;
  }}
  .dot {{ width: 7px; height: 7px; border-radius: 50%; background: var(--mint); box-shadow: 0 0 10px var(--mint); }}
  h1 {{ margin: 0 0 12px; font-size: clamp(34px, 5.5vw, 52px); font-weight: 600; letter-spacing: -0.03em; line-height: 1.06; }}
  .lead {{ margin: 0 auto 28px; max-width: 600px; color: var(--muted); font-size: 17px; line-height: 1.6; }}
  .actions {{ display: flex; flex-wrap: wrap; justify-content: center; gap: 12px; margin-bottom: 14px; }}
  .btn {{
    display: inline-flex; align-items: center; justify-content: center;
    padding: 13px 26px; border-radius: 999px; text-decoration: none;
    font-size: 15px; font-weight: 600; letter-spacing: -0.01em;
    transition: transform 0.18s ease, background 0.18s ease, border-color 0.18s ease;
  }}
  .btn:hover {{ transform: translateY(-1px); }}
  .btn.primary {{ background: var(--accent); color: #fff; box-shadow: 0 12px 32px rgba(250, 45, 72, 0.28); }}
  .btn.primary:hover {{ background: var(--accent-hi); }}
  .btn.ghost {{ background: var(--surface-hi); color: var(--ink); border: 1px solid var(--hairline-hi); }}
  .submeta {{ color: var(--subtle); font-size: 13px; font-variant-numeric: tabular-nums; }}
  .note {{ margin: 16px auto 0; max-width: 600px; color: var(--subtle); font-size: 13px; line-height: 1.6; }}
  .steps {{ display: grid; grid-template-columns: repeat(3, 1fr); gap: 16px; margin-bottom: 48px; }}
  .step {{ background: var(--surface); border: 1px solid var(--hairline); border-radius: 16px; padding: 20px 22px; }}
  .step-num {{ color: var(--accent-hi); font-size: 12px; font-weight: 600; margin-bottom: 6px; font-variant-numeric: tabular-nums; }}
  .step h3 {{ margin: 0 0 6px; font-size: 15px; font-weight: 600; }}
  .step p {{ margin: 0; color: var(--muted); font-size: 13px; line-height: 1.55; }}
  .panel {{ background: var(--surface); border: 1px solid var(--hairline); border-radius: 18px; padding: 24px 28px; }}
  .panel-head {{ display: flex; align-items: baseline; justify-content: space-between; gap: 12px; margin-bottom: 16px; }}
  .panel-head h2 {{ margin: 0; font-size: 17px; font-weight: 600; letter-spacing: -0.01em; }}
  .panel-links {{ font-size: 13px; color: var(--subtle); }}
  table {{ width: 100%; border-collapse: collapse; font-size: 13.5px; font-variant-numeric: tabular-nums; }}
  th {{ text-align: left; padding: 10px 8px; color: var(--subtle); font-weight: 500; border-bottom: 1px solid var(--hairline); }}
  td {{ padding: 12px 8px; border-bottom: 1px solid rgba(255, 255, 255, 0.04); vertical-align: middle; }}
  tr:last-child td {{ border-bottom: none; }}
  a {{ color: var(--ink); text-decoration: none; border-bottom: 1px solid rgba(255, 255, 255, 0.22); }}
  a:hover {{ color: var(--accent-hi); border-bottom-color: var(--accent-hi); }}
  .btn {{ border-bottom: 1px solid transparent; }}
  .btn.ghost {{ border-bottom-color: var(--hairline-hi); }}
  code {{
    font-family: ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace;
    background: var(--surface-hi); color: #d6d6de; padding: 2px 7px; border-radius: 6px; font-size: 12px;
  }}
  footer {{ margin-top: 32px; text-align: center; color: var(--subtle); font-size: 12.5px; }}
  @media (max-width: 680px) {{
    main {{ padding: 48px 18px 64px; }}
    .steps {{ grid-template-columns: 1fr; }}
    .panel {{ padding: 18px; overflow-x: auto; }}
  }}
</style>
</head>
<body>
<div class="ambient"></div>
<main>
  <section class="hero">
    <div class="badge"><span class="dot"></span>v{html.escape(version)} · Build {build_num} · Switch OLED / TV</div>
    <h1>CloudTune NX</h1>
    <p class="lead">{html.escape(notes)}</p>
    <div class="actions">
      <a class="btn primary" href="{html.escape(aliyun_prefix)}/{html.escape(sd_zip_name)}">下载 SD 卡整合包 · {fmt_size(sd_zip_size)}</a>
      {fwd_block if forwarder_nsp.is_file() else ""}
    </div>
    <div class="submeta">{html.escape(sd_zip_name)} · 发布于 {html.escape(published_utc)}</div>
    {"" if forwarder_nsp.is_file() else fwd_block}
  </section>

  <section class="steps" aria-label="安装步骤">
    <div class="step">
      <div class="step-num">01</div>
      <h3>解压至 SD 卡根目录</h3>
      <p>合并覆盖主程序、后台音频服务、Tesla 覆盖层与证书文件，保持目录结构不变。</p>
    </div>
    <div class="step">
      <div class="step-num">02</div>
      <h3>重启 Nintendo Switch</h3>
      <p>重新进入 Atmosphère 使后台音频模块自动加载，建议按住 R 启动完整内存模式。</p>
    </div>
    <div class="step">
      <div class="step-num">03</div>
      <h3>自动静默 OTA 更新</h3>
      <p>此后每次启动应用都会自动从阿里云 HTTPS OTA 校验 SHA-256 并平滑升级，异常时自动回滚保护。</p>
    </div>
  </section>

  <section class="panel">
    <div class="panel-head">
      <h2>组件与校验清单</h2>
      <div class="panel-links">
        <a href="{html.escape(aliyun_base_url)}/latest.json">latest.json</a> ·
        <a href="{html.escape(aliyun_prefix)}/SHA256SUMS">SHA256SUMS</a>
      </div>
    </div>
    <table>
      <thead><tr><th>文件</th><th>SD 卡路径</th><th>大小</th><th>SHA-256</th></tr></thead>
      <tbody>{"".join(rows_html)}</tbody>
    </table>
  </section>

  <footer>CloudTune NX OTA · Aliyun HTTPS · SHA-256 Verified</footer>
</main>
</body>
</html>
"""
(stage / "index.html").write_text(index_html, encoding="utf-8")
print(f"Validated {len(copied)} OTA artifacts + SD ZIP ({sd_zip_size:,} B) for {release_id}.")
PY

if [[ "$dry_run" == "1" ]]; then
    echo "Dry run complete."
    if [[ "$target" == "github" || "$target" == "both" ]]; then
        echo "--- GitHub Release bundle (${gh_repo} @ ${gh_tag}) ---"
        echo "  Asset: $(cat "$tmp_stage/sd_zip_name.txt") ($(cat "$tmp_stage/sd_zip_size.txt") B, sha256=$(cat "$tmp_stage/sd_zip_sha256.txt"))"
    fi
    if [[ "$target" == "aliyun" || "$target" == "both" ]]; then
        echo "--- Aliyun manifest (${base_url}) ---"
        cat "$tmp_stage/aliyun-latest.json"
    fi
    exit 0
fi

verify_live_manifest() {
    local manifest_url="$1"
    local expected_ver="$2"
    local expected_build="$3"
    local live_manifest=""
    local attempt=0
    for attempt in 1 2 3 4 5 6; do
        if live_manifest="$(curl -fsSL --max-redirs 8 --cacert "$cacert" -H "Cache-Control: no-cache" -A "CloudTuneNX-OTA/1.0" "$manifest_url" 2>/dev/null)"; then
            if python3 - "$live_manifest" "$expected_ver" "$expected_build" <<'CHK'
import json, sys
m = json.loads(sys.argv[1])
sys.exit(0 if m.get("version") == sys.argv[2] and m.get("build") == int(sys.argv[3]) else 1)
CHK
            then
                break
            fi
        fi
        echo "  Waiting for CDN propagation of ${manifest_url} (attempt ${attempt}/6)..."
        sleep 2
    done
    [[ -n "$live_manifest" ]] || { echo "Failed to fetch live manifest: ${manifest_url}" >&2; return 1; }

    python3 - "$live_manifest" "$cacert" "$expected_ver" "$expected_build" <<'PY'
import hashlib, json, subprocess, sys

manifest = json.loads(sys.argv[1])
cacert = sys.argv[2]
expected_ver = sys.argv[3]
expected_build = int(sys.argv[4])
assert manifest["version"] == expected_ver and manifest["build"] == expected_build, manifest

for a in manifest["artifacts"]:
    out = subprocess.check_output(
        ["curl", "-fsSLI", "--max-redirs", "8", "--cacert", cacert,
         "-A", "CloudTuneNX-OTA/1.0", a["url"]],
        text=True,
    )
    cl = None
    for line in out.splitlines():
        if line.lower().startswith("content-length:"):
            cl = int(line.split(":", 1)[1].strip())
    assert cl == a["bytes"], f"{a['id']} Content-Length mismatch: {cl} != {a['bytes']}"
    print(f"  OK {a['id']:10s} {a['bytes']:>10,} B  {a['url']}")

# Spot-check actual downloaded bytes + SHA-256 on toolbox.json.
tb = next(a for a in manifest["artifacts"] if a["id"] == "toolbox")
tb_bytes = subprocess.check_output(
    ["curl", "-fsSL", "--max-redirs", "8", "--cacert", cacert,
     "-A", "CloudTuneNX-OTA/1.0", tb["url"]],
)
assert hashlib.sha256(tb_bytes).hexdigest() == tb["sha256"], "Live toolbox.json SHA-256 mismatch"
print(f"Live OTA manifest verified: v{expected_ver}-b{expected_build}")
PY
}

if [[ "$target" == "github" || "$target" == "both" ]]; then
    command -v gh >/dev/null 2>&1 || { echo "gh CLI is required for --target github" >&2; exit 1; }
    gh auth status >/dev/null 2>&1 || { echo "gh CLI is not authenticated" >&2; exit 1; }

    sd_zip_name="$(cat "$tmp_stage/sd_zip_name.txt")"
    sd_zip_size="$(cat "$tmp_stage/sd_zip_size.txt")"
    sd_zip_path="$tmp_stage/$release_id/$sd_zip_name"

    gh_title="CloudTune NX v${version}"
    if [[ "$build_num" != "1" ]]; then
        gh_title="CloudTune NX v${release_id}"
    fi
    gh_notes_args=()
    if [[ -n "$notes_file" && -f "$notes_file" ]]; then
        gh_notes_args=(--notes-file "$notes_file")
    else
        gh_notes_args=(--notes "${notes:-CloudTune NX ${version} (build ${build_num})}")
    fi

    echo "[2/4] Publishing GitHub Release ${gh_tag} on ${gh_repo} (bundle only: ${sd_zip_name})..."
    if gh release view "$gh_tag" --repo "$gh_repo" >/dev/null 2>&1; then
        echo "  Release ${gh_tag} already exists; uploading ${sd_zip_name} and pruning extra assets..."
        gh release upload "$gh_tag" --repo "$gh_repo" --clobber "$sd_zip_path"
    else
        echo "  Creating draft release ${gh_tag}, uploading ${sd_zip_name}, then publishing atomically..."
        gh release create "$gh_tag" --repo "$gh_repo" --draft --title "$gh_title" "${gh_notes_args[@]}"
        gh release upload "$gh_tag" --repo "$gh_repo" --clobber "$sd_zip_path"
    fi

    # Publish/activate release atomically via GitHub REST API (works across all gh CLI versions).
    gh_rel_id="$(gh api "repos/${gh_repo}/releases?per_page=30" --jq ".[] | select(.tag_name == \"${gh_tag}\") | .id" | head -n 1)"
    [[ -n "$gh_rel_id" ]] || { echo "Failed to resolve GitHub release ID for ${gh_tag}" >&2; exit 1; }

    # Ensure the release exposes ONLY the SD bundle archive.
    while IFS=$'\t' read -r stale_id stale_name; do
        [[ -n "$stale_id" ]] || continue
        if [[ "$stale_name" != "$sd_zip_name" ]]; then
            echo "  Pruning extra GitHub release asset: ${stale_name}"
            gh api -X DELETE "repos/${gh_repo}/releases/assets/${stale_id}" >/dev/null
        fi
    done < <(gh api "repos/${gh_repo}/releases/${gh_rel_id}/assets" --jq '.[] | "\(.id)\t\(.name)"')

    if [[ -n "$notes_file" && -f "$notes_file" ]]; then
        gh_body="$(cat "$notes_file")"
    else
        gh_body="${notes:-CloudTune NX ${version} (build ${build_num})}"
    fi
    gh api -X PATCH "repos/${gh_repo}/releases/${gh_rel_id}" \
        -f "tag_name=${gh_tag}" \
        -f "name=${gh_title}" \
        -f "body=${gh_body}" \
        -F "draft=false" \
        -F "prerelease=false" \
        -f "make_latest=true" >/dev/null

    echo "[3/4] Verifying live GitHub Release bundle asset with bundled cacert.pem..."
    gh_asset_url="https://github.com/${gh_repo}/releases/download/${gh_tag}/${sd_zip_name}"
    gh_assets_json="$(gh api "repos/${gh_repo}/releases/${gh_rel_id}/assets")"
    python3 - "$gh_assets_json" "$sd_zip_name" "$sd_zip_size" "$cacert" "$gh_asset_url" <<'PY'
import json, subprocess, sys

assets = json.loads(sys.argv[1])
expected_name = sys.argv[2]
expected_size = int(sys.argv[3])
cacert = sys.argv[4]
asset_url = sys.argv[5]

names = [a["name"] for a in assets]
assert names == [expected_name], f"Expected only [{expected_name}], got {names}"
assert assets[0]["size"] == expected_size, f"Size mismatch: {assets[0]['size']} != {expected_size}"

out = subprocess.check_output(
    ["curl", "-fsSLI", "--max-redirs", "8", "--cacert", cacert,
     "-A", "CloudTuneNX-OTA/1.0", asset_url],
    text=True,
)
cl = None
for line in out.splitlines():
    if line.lower().startswith("content-length:"):
        cl = int(line.split(":", 1)[1].strip())
assert cl == expected_size, f"GitHub asset Content-Length mismatch: {cl} != {expected_size}"
print(f"  OK bundle     {expected_size:>10,} B  {asset_url}")
PY
fi

if [[ "$target" == "aliyun" || "$target" == "both" ]]; then
    remote_tmp="${remote_root}/releases/.staging-${release_id}-$$"
    remote_final="${remote_root}/releases/${release_id}"

    echo "[2/4] Uploading ${release_id} to ${ssh_host}:${remote_final}..."
    ssh "$ssh_host" "bash -s" -- "$remote_root" "$remote_tmp" <<'REMOTE'
set -euo pipefail
mkdir -p "$1/releases"
rm -rf "$2"
mkdir -p "$2"
REMOTE
    scp -q "$tmp_stage/$release_id/"* "${ssh_host}:${remote_tmp}/"
    scp -q "$tmp_stage/aliyun-latest.json" "${ssh_host}:${remote_root}/latest.json.tmp.$$"
    scp -q "$tmp_stage/index.html" "${ssh_host}:${remote_root}/index.html.tmp.$$"

    echo "[3/4] Verifying remote checksums and atomically activating Aliyun release..."
    ssh "$ssh_host" "bash -s" -- "$remote_tmp" "$remote_final" "$remote_root" "$$" <<'REMOTE'
set -euo pipefail
remote_tmp="$1"
remote_final="$2"
remote_root="$3"
pid="$4"

cd "$remote_tmp"
sha256sum -c SHA256SUMS
chmod 644 *
chmod 755 "$remote_tmp"

if [[ -d "$remote_final" ]]; then
    backup="${remote_final}.old.${pid}"
    mv "$remote_final" "$backup"
    mv "$remote_tmp" "$remote_final"
    rm -rf "$backup"
else
    mv "$remote_tmp" "$remote_final"
fi

chmod 644 "${remote_root}/latest.json.tmp.${pid}" "${remote_root}/index.html.tmp.${pid}"
mv -f "${remote_root}/latest.json.tmp.${pid}" "${remote_root}/latest.json"
mv -f "${remote_root}/index.html.tmp.${pid}" "${remote_root}/index.html"
REMOTE

    echo "[4/4] Verifying live Aliyun HTTPS endpoints with bundled cacert.pem..."
    verify_live_manifest "${base_url}/latest.json" "$version" "$build_num"
fi
