#!/usr/bin/env bash
# Atomically publish a verified CloudTune NX OTA release to the aliyun HTTPS server.
# Usage:
#   scripts/publish-ota.sh [--build N] [--notes "..."] [--host aliyun] [--dry-run]
set -euo pipefail

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$repo_root"

ssh_host="${OTA_SSH_HOST:-aliyun}"
remote_root="${OTA_REMOTE_ROOT:-/var/www/cloudtune-ota}"
base_url="${OTA_BASE_URL:-https://8.138.199.108/cloudtune-ota}"
build_num="${CLOUDTUNE_OTA_BUILD:-1}"
notes=""
dry_run=0
switch_build="${SWITCH_BUILD_DIR:-build/switch}"
overlay_build="${OVERLAY_BUILD_DIR:-build/overlay}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build) build_num="${2:-}"; shift 2 ;;
        --notes) notes="${2:-}"; shift 2 ;;
        --host) ssh_host="${2:-}"; shift 2 ;;
        --base-url) base_url="${2:-}"; shift 2 ;;
        --dry-run) dry_run=1; shift ;;
        -h|--help) sed -n '2,4p' "$0"; exit 0 ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
done

[[ "$build_num" =~ ^[1-9][0-9]*$ ]] || { echo "Invalid --build number: $build_num" >&2; exit 2; }
base_url="${base_url%/}"

version="$(python3 -c 'import pathlib, re; print(re.search(r"project\(CloudTuneNX\s+VERSION\s+(\d+\.\d+\.\d+)\b", pathlib.Path("CMakeLists.txt").read_text()).group(1))')"
release_id="${version}-b${build_num}"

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

echo "[1/4] Staging and validating OTA release ${release_id}..."
python3 - "$tmp_stage" "$version" "$build_num" "$release_id" "$base_url" "$notes" \
    "$nro" "$bg_nsp" "$ovl" "$toolbox" "$cacert" "$forwarder_nsp" <<'PY'
import datetime, hashlib, html, json, pathlib, shutil, struct, sys, zipfile

stage = pathlib.Path(sys.argv[1])
version = sys.argv[2]
build_num = int(sys.argv[3])
release_id = sys.argv[4]
base_url = sys.argv[5]
notes = sys.argv[6] or f"CloudTune NX {version} (build {build_num})"
nro, bg_nsp, ovl, toolbox, cacert, forwarder_nsp = [pathlib.Path(p) for p in sys.argv[7:13]]

def sha256(p: pathlib.Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()

# Validate binary headers before staging.
nro_hdr = nro.read_bytes()[:0x80]
assert nro_hdr[0x10:0x14] == b"NRO0", "CloudTune.nro has invalid NRO0 magic"
assert struct.unpack_from("<I", nro_hdr, 0x18)[0] <= nro.stat().st_size, "CloudTune.nro size mismatch"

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

artifacts = []
sums = []
for aid, fname, sd_path, src, relaunch, reboot in specs:
    dst = rel_dir / fname
    shutil.copyfile(src, dst)
    digest = sha256(dst)
    size = dst.stat().st_size
    sums.append(f"{digest}  {fname}")
    entry = {
        "id": aid,
        "path": sd_path,
        "url": f"{base_url}/releases/{release_id}/{fname}",
        "sha256": digest,
        "bytes": size,
    }
    if relaunch:
        entry["relaunch"] = True
    if reboot:
        entry["reboot_required"] = True
    artifacts.append(entry)

if forwarder_nsp.is_file():
    fwd_dst = rel_dir / forwarder_nsp.name
    shutil.copyfile(forwarder_nsp, fwd_dst)
    sums.append(f"{sha256(fwd_dst)}  {forwarder_nsp.name}")

# Build a ready-to-extract Switch SD card ZIP containing the exact SD layout.
sd_zip_name = f"CloudTuneNX-{release_id}-sd.zip"
sd_zip_path = rel_dir / sd_zip_name
with zipfile.ZipFile(sd_zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
    for aid, fname, sd_path, src, _, _ in specs:
        zf.write(rel_dir / fname, arcname=sd_path)
sd_zip_sha = sha256(sd_zip_path)
sd_zip_size = sd_zip_path.stat().st_size
sums.append(f"{sd_zip_sha}  {sd_zip_name}")

(rel_dir / "SHA256SUMS").write_text("\n".join(sums) + "\n", encoding="utf-8")

published_utc = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
manifest = {
    "schema_version": 1,
    "channel": "stable",
    "version": version,
    "build": build_num,
    "published_utc": published_utc,
    "min_version": "0.1.0",
    "notes": notes,
    "sd_zip_url": f"{base_url}/releases/{release_id}/{sd_zip_name}",
    "sd_zip_sha256": sd_zip_sha,
    "sd_zip_bytes": sd_zip_size,
    "artifacts": artifacts,
}
if forwarder_nsp.is_file():
    manifest["forwarder_nsp_url"] = f"{base_url}/releases/{release_id}/{forwarder_nsp.name}"
(stage / "latest.json").write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
(rel_dir / "manifest.json").write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

def fmt_size(n: int) -> str:
    for unit in ("B", "KB", "MB", "GB"):
        if n < 1024 or unit == "GB":
            return f"{n:.2f} {unit}" if unit != "B" else f"{n} B"
        n /= 1024.0
    return f"{n} B"

rows_html = []
for a in artifacts:
    fname = a["url"].rsplit("/", 1)[-1]
    rows_html.append(
        f'<tr><td><a href="{html.escape(a["url"])}">{html.escape(fname)}</a></td>'
        f'<td><code>{html.escape(a["path"])}</code></td>'
        f'<td>{fmt_size(a["bytes"])}</td>'
        f'<td><code>{a["sha256"][:16]}…</code></td></tr>'
    )

fwd_block = ""
if forwarder_nsp.is_file():
    fwd_url = f"{base_url}/releases/{release_id}/{forwarder_nsp.name}"
    fwd_block = (
        f'<a class="btn ghost" href="{html.escape(fwd_url)}">'
        f'桌面快捷方式 NSP · {fmt_size(forwarder_nsp.stat().st_size)}</a>'
    )
else:
    fwd_block = (
        '<p class="note">桌面快捷方式 <code>CloudTune-Forwarder.nsp</code> 需使用个人 '
        '<code>prod.keys</code> 本地运行 <code>bash scripts/build-frontend-nsp.sh --keys /path/to/prod.keys</code> 生成。</p>'
    )

index_html = f"""<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>CloudTune NX · v{html.escape(version)} (b{build_num})</title>
<style>
  :root {{
    --bg: #070709;
    --surface: #111115;
    --surface-hi: #18181e;
    --ink: #f5f5f7;
    --muted: #9898a2;
    --subtle: #63636b;
    --accent: #fa2d48;
    --accent-hi: #ff4d64;
    --hairline: rgba(255, 255, 255, 0.08);
    --hairline-hi: rgba(255, 255, 255, 0.16);
  }}
  * {{ box-sizing: border-box; }}
  html, body {{
    margin: 0; padding: 0;
    background: var(--bg);
    color: var(--ink);
    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Display", "SF Pro Text", "PingFang SC", "Helvetica Neue", sans-serif;
    -webkit-font-smoothing: antialiased;
    line-height: 1.6;
  }}
  .ambient {{
    position: fixed; inset: 0 0 auto 0; height: 480px; pointer-events: none; z-index: 0;
    background: radial-gradient(ellipse 68% 60% at 50% -10%, rgba(250, 45, 72, 0.16), transparent 72%);
  }}
  main {{ position: relative; z-index: 1; max-width: 820px; margin: 0 auto; padding: 72px 24px 96px; }}
  .hero {{ text-align: center; margin-bottom: 56px; }}
  .badge {{
    display: inline-flex; align-items: center; gap: 8px;
    padding: 5px 14px; border-radius: 999px;
    background: rgba(255, 255, 255, 0.05); border: 1px solid var(--hairline);
    color: var(--muted); font-size: 13px; letter-spacing: 0.01em; margin-bottom: 20px;
  }}
  .dot {{ width: 7px; height: 7px; border-radius: 50%; background: #32d74b; box-shadow: 0 0 10px rgba(50, 215, 75, 0.7); }}
  h1 {{
    margin: 0 0 12px; font-size: clamp(36px, 6vw, 52px); font-weight: 650;
    letter-spacing: -0.03em; line-height: 1.08;
  }}
  .lead {{ margin: 0 auto 32px; max-width: 540px; color: var(--muted); font-size: 17px; }}
  .actions {{ display: flex; flex-wrap: wrap; justify-content: center; gap: 12px; margin-bottom: 16px; }}
  .btn {{
    display: inline-flex; align-items: center; justify-content: center; gap: 10px;
    padding: 14px 28px; border-radius: 999px; font-size: 15px; font-weight: 600;
    text-decoration: none; transition: transform 0.16s ease, background 0.16s ease, border-color 0.16s ease;
    cursor: pointer; border: 1px solid transparent;
  }}
  .btn.primary {{
    background: var(--accent); color: #fff;
    box-shadow: 0 10px 30px rgba(250, 45, 72, 0.28);
  }}
  .btn.primary:hover {{ background: var(--accent-hi); transform: translateY(-1px); }}
  .btn.ghost {{
    background: rgba(255, 255, 255, 0.06); color: var(--ink); border-color: var(--hairline-hi);
  }}
  .btn.ghost:hover {{ background: rgba(255, 255, 255, 0.11); transform: translateY(-1px); }}
  .submeta {{ color: var(--subtle); font-size: 13px; font-variant-numeric: tabular-nums; }}
  .note {{ color: var(--subtle); font-size: 13px; max-width: 560px; margin: 14px auto 0; }}
  .steps {{
    display: grid; grid-template-columns: repeat(3, 1fr); gap: 16px;
    margin-bottom: 48px;
  }}
  .step {{
    background: var(--surface); border: 1px solid var(--hairline);
    border-radius: 16px; padding: 20px 22px;
  }}
  .step-num {{ color: var(--accent-hi); font-size: 12px; font-weight: 600; margin-bottom: 6px; font-variant-numeric: tabular-nums; }}
  .step h3 {{ margin: 0 0 6px; font-size: 15px; font-weight: 600; }}
  .step p {{ margin: 0; color: var(--muted); font-size: 13px; line-height: 1.55; }}
  .panel {{
    background: var(--surface); border: 1px solid var(--hairline);
    border-radius: 18px; padding: 24px 28px;
  }}
  .panel-head {{
    display: flex; align-items: baseline; justify-content: space-between; gap: 12px;
    margin-bottom: 16px;
  }}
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
    background: var(--surface-hi); color: #d6d6de;
    padding: 2px 7px; border-radius: 6px; font-size: 12px;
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
      <a class="btn primary" href="{html.escape(base_url)}/releases/{html.escape(release_id)}/{html.escape(sd_zip_name)}">下载 SD 卡整合包 · {fmt_size(sd_zip_size)}</a>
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
      <p>此后每次启动应用都会自动校验 SHA-256 并平滑升级，异常时自动回滚保护。</p>
    </div>
  </section>

  <section class="panel">
    <div class="panel-head">
      <h2>组件与校验清单</h2>
      <div class="panel-links">
        <a href="{html.escape(base_url)}/latest.json">latest.json</a> ·
        <a href="{html.escape(base_url)}/releases/{html.escape(release_id)}/SHA256SUMS">SHA256SUMS</a>
      </div>
    </div>
    <table>
      <thead><tr><th>文件</th><th>SD 卡路径</th><th>大小</th><th>SHA-256</th></tr></thead>
      <tbody>{"".join(rows_html)}</tbody>
    </table>
  </section>

  <footer>CloudTune NX OTA Server · HTTPS Verified · Zero Telemetry</footer>
</main>
</body>
</html>
"""
(stage / "index.html").write_text(index_html, encoding="utf-8")
print(f"Validated {len(artifacts)} OTA artifacts + SD ZIP ({sd_zip_size:,} B) for {release_id}.")
PY

if [[ "$dry_run" == "1" ]]; then
    echo "Dry run complete. Generated manifest:"
    cat "$tmp_stage/latest.json"
    exit 0
fi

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
scp -q "$tmp_stage/latest.json" "${ssh_host}:${remote_root}/latest.json.tmp.$$"
scp -q "$tmp_stage/index.html" "${ssh_host}:${remote_root}/index.html.tmp.$$"

echo "[3/4] Verifying remote checksums and atomically activating release..."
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

echo "[4/4] Verifying live HTTPS endpoints with bundled cacert.pem..."
live_manifest="$(curl -fsS --cacert "$cacert" "${base_url}/latest.json")"
python3 - "$live_manifest" "$cacert" "$version" "$build_num" <<'PY'
import json, subprocess, sys

manifest = json.loads(sys.argv[1])
cacert = sys.argv[2]
expected_ver = sys.argv[3]
expected_build = int(sys.argv[4])
assert manifest["version"] == expected_ver and manifest["build"] == expected_build, manifest
for a in manifest["artifacts"]:
    out = subprocess.check_output(
        ["curl", "-fsSI", "--cacert", cacert, a["url"]],
        text=True,
    )
    cl = None
    for line in out.splitlines():
        if line.lower().startswith("content-length:"):
            cl = int(line.split(":", 1)[1].strip())
    assert cl == a["bytes"], f"{a['id']} Content-Length mismatch: {cl} != {a['bytes']}"
    print(f"  OK {a['id']:10s} {a['bytes']:>10,} B  {a['url']}")
print(f"Live OTA manifest verified: v{expected_ver}-b{expected_build}")
PY
