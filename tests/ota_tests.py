#!/usr/bin/env python3
"""End-to-end OTA tests: verification, incremental skip, tamper rejection, and boot-loop rollback."""
import hashlib
import http.server
import json
import pathlib
import struct
import subprocess
import sys
import tempfile
import threading


def make_nro(tag: bytes, size: int = 2048) -> bytes:
    buf = bytearray(size)
    buf[0x10:0x14] = b"NRO0"
    struct.pack_into("<I", buf, 0x18, size)
    buf[0x80:0x80 + len(tag)] = tag
    return bytes(buf)


def make_pfs0(tag: bytes) -> bytes:
    return b"PFS0" + struct.pack("<III", 0, 0, 0) + tag


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class OtaFixtureServer:
    def __init__(self):
        self.files = {}
        self.redirects = {}
        self.requests = []
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                outer.requests.append(self.path)
                if self.path in outer.redirects:
                    self.send_response(302)
                    self.send_header("Location", outer.redirects[self.path])
                    self.end_headers()
                    return
                payload = outer.files.get(self.path)
                if payload is None:
                    self.send_response(404)
                    self.end_headers()
                    return
                self.send_response(200)
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

            def log_message(self, fmt, *args):
                pass

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def url(self, path: str) -> str:
        return f"http://127.0.0.1:{self.port}{path}"

    def close(self):
        self.server.shutdown()
        self.server.server_close()


def run_cli(binary: str, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run([binary, *args], text=True, capture_output=True)


def main():
    binary = sys.argv[1]
    res = run_cli(binary, "--unit")
    assert res.returncode == 0, res.stderr + res.stdout

    srv = OtaFixtureServer()
    try:
        with tempfile.TemporaryDirectory(prefix="ctnx-ota-test-") as td:
            root = pathlib.Path(td)
            sd = root / "sd"
            state = root / "state"
            state.mkdir(parents=True)

            # Seed initial v0.3.1 installation on SD.
            nro_v1 = make_nro(b"CLOUDTUNE-V1")
            bg_v1 = make_pfs0(b"BG-V1")
            ovl_v1 = make_nro(b"OVL-V1", 1024)
            tb_v1 = json.dumps({"name": "CloudTune", "tid": "42000000004E434D"}).encode()
            ca_v1 = b"-----BEGIN CERTIFICATE-----\nV1\n-----END CERTIFICATE-----\n"

            def seed_file(rel: str, data: bytes):
                p = sd / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(data)

            seed_file("switch/CloudTune/CloudTune.nro", nro_v1)
            seed_file("atmosphere/contents/42000000004E434D/exefs.nsp", bg_v1)
            seed_file("switch/.overlays/CloudTune.ovl", ovl_v1)
            seed_file("atmosphere/contents/42000000004E434D/toolbox.json", tb_v1)
            seed_file("config/netease-switch/cacert.pem", ca_v1)

            def publish(version: str, build: int, nro: bytes, bg: bytes, ovl: bytes,
                        tamper_nro_bytes=None):
                srv.files["/rel/CloudTune.nro"] = tamper_nro_bytes if tamper_nro_bytes is not None else nro
                srv.files["/rel/exefs.nsp"] = bg
                srv.files["/rel/CloudTune.ovl"] = ovl
                srv.files["/rel/toolbox.json"] = tb_v1
                srv.files["/rel/cacert.pem"] = ca_v1
                manifest = {
                    "schema_version": 1,
                    "channel": "stable",
                    "version": version,
                    "build": build,
                    "published_utc": "2026-12-12T00:00:00Z",
                    "min_version": "0.1.0",
                    "notes": f"Release {version}-b{build}",
                    "artifacts": [
                        {"id": "app", "path": "switch/CloudTune/CloudTune.nro",
                         "url": srv.url("/rel/CloudTune.nro"), "sha256": sha256(nro),
                         "bytes": len(nro), "relaunch": True},
                        {"id": "background", "path": "atmosphere/contents/42000000004E434D/exefs.nsp",
                         "url": srv.url("/rel/exefs.nsp"), "sha256": sha256(bg),
                         "bytes": len(bg), "reboot_required": True},
                        {"id": "overlay", "path": "switch/.overlays/CloudTune.ovl",
                         "url": srv.url("/rel/CloudTune.ovl"), "sha256": sha256(ovl),
                         "bytes": len(ovl)},
                        {"id": "toolbox", "path": "atmosphere/contents/42000000004E434D/toolbox.json",
                         "url": srv.url("/rel/toolbox.json"), "sha256": sha256(tb_v1),
                         "bytes": len(tb_v1)},
                        {"id": "cacert", "path": "config/netease-switch/cacert.pem",
                         "url": srv.url("/rel/cacert.pem"), "sha256": sha256(ca_v1),
                         "bytes": len(ca_v1)},
                    ],
                }
                srv.files["/latest.json"] = json.dumps(manifest).encode()

            # Scenario 1: Same version -> up_to_date, no artifact downloads.
            publish("0.3.1", 1, nro_v1, bg_v1, ovl_v1)
            srv.requests.clear()
            r = run_cli(binary, "--apply", str(sd), str(state), srv.url("/latest.json"), "0.3.1", "1", "0")
            assert r.returncode == 0 and "phase=up_to_date" in r.stdout, r.stdout + r.stderr
            assert srv.requests == ["/latest.json"], f"Unexpected downloads: {srv.requests}"

            # Scenario 2: Tampered NRO (SHA-256 mismatch) -> rejected cleanly, SD untouched.
            nro_v2 = make_nro(b"CLOUDTUNE-V2")
            tampered = bytearray(nro_v2)
            tampered[-1] ^= 0xFF
            publish("0.3.2", 1, nro_v2, bg_v1, ovl_v1, tamper_nro_bytes=bytes(tampered))
            r = run_cli(binary, "--apply", str(sd), str(state), srv.url("/latest.json"), "0.3.1", "1", "0")
            assert r.returncode == 2 and "phase=error" in r.stdout, r.stdout + r.stderr
            assert (sd / "switch/CloudTune/CloudTune.nro").read_bytes() == nro_v1

            # Scenario 3: Valid SHA-256 but bad NRO magic -> rejected before install.
            bad_magic = b"GARBAGE_NOT_AN_NRO" + b"\x00" * 512
            publish("0.3.2", 1, bad_magic, bg_v1, ovl_v1)
            r = run_cli(binary, "--apply", str(sd), str(state), srv.url("/latest.json"), "0.3.1", "1", "0")
            assert r.returncode == 2 and "phase=error" in r.stdout, r.stdout + r.stderr
            assert (sd / "switch/CloudTune/CloudTune.nro").read_bytes() == nro_v1

            # Scenario 4: Clean incremental OTA to v0.3.2-b1 (only nro & bg changed; ovl/toolbox/cacert skipped!).
            bg_v2 = make_pfs0(b"BG-V2")
            publish("0.3.2", 1, nro_v2, bg_v2, ovl_v1)
            srv.requests.clear()
            r = run_cli(binary, "--apply", str(sd), str(state), srv.url("/latest.json"), "0.3.1", "1", "0")
            assert r.returncode == 0 and "phase=ready_to_relaunch" in r.stdout, r.stdout + r.stderr
            assert "relaunch=1" in r.stdout and "reboot=1" in r.stdout and "backup=1" in r.stdout, r.stdout
            assert set(srv.requests) == {"/latest.json", "/rel/CloudTune.nro", "/rel/exefs.nsp"}, srv.requests
            assert (sd / "switch/CloudTune/CloudTune.nro").read_bytes() == nro_v2
            assert (sd / "switch/CloudTune/CloudTune.nro.bak").read_bytes() == nro_v1
            assert (sd / "atmosphere/contents/42000000004E434D/exefs.nsp").read_bytes() == bg_v2
            assert (sd / "atmosphere/contents/42000000004E434D/exefs.nsp.bak").read_bytes() == bg_v1
            ota_log = (state / "ota.log").read_text(encoding="utf-8")
            assert "install_all_ok" in ota_log, ota_log

            # Scenario 5: Anti-boot-loop automatic rollback after 3 unconfirmed crashes of v0.3.2-b1.
            r1 = run_cli(binary, "--boot-check", str(sd), str(state), "0.3.2", "1", "0")
            assert "boot=pending" in r1.stdout, r1.stdout
            r2 = run_cli(binary, "--boot-check", str(sd), str(state), "0.3.2", "1", "0")
            assert "boot=pending" in r2.stdout, r2.stdout
            r3 = run_cli(binary, "--boot-check", str(sd), str(state), "0.3.2", "1", "0")
            assert "boot=rolled_back" in r3.stdout, r3.stdout
            assert (sd / "switch/CloudTune/CloudTune.nro").read_bytes() == nro_v1
            assert (sd / "atmosphere/contents/42000000004E434D/exefs.nsp").read_bytes() == bg_v1

            # Auto-OTA must NOT re-download the failed v0.3.2-b1 automatically.
            srv.requests.clear()
            r_skip = run_cli(binary, "--apply", str(sd), str(state), srv.url("/latest.json"), "0.3.1", "1", "0")
            assert r_skip.returncode == 0 and "phase=up_to_date" in r_skip.stdout, r_skip.stdout
            assert srv.requests == ["/latest.json"], srv.requests

            # Manual OTA CAN retry v0.3.2-b1 explicitly.
            r_retry = run_cli(binary, "--apply", str(sd), str(state), srv.url("/latest.json"), "0.3.1", "1", "1")
            assert r_retry.returncode == 0 and "phase=ready_to_relaunch" in r_retry.stdout, r_retry.stdout

            # Scenario 6: Healthy boot confirmation prevents rollback across subsequent boots.
            r_ok = run_cli(binary, "--boot-check", str(sd), str(state), "0.3.2", "1", "1")
            assert "boot=pending" in r_ok.stdout, r_ok.stdout
            for _ in range(4):
                r_norm = run_cli(binary, "--boot-check", str(sd), str(state), "0.3.2", "1", "0")
                assert "boot=normal" in r_norm.stdout, r_norm.stdout

            # Scenario 7: Manual rollback restores v0.3.1 cleanly.
            r_rb = run_cli(binary, "--rollback", str(sd), str(state), "0.3.2", "1")
            assert r_rb.returncode == 0 and "phase=rolled_back" in r_rb.stdout, r_rb.stdout
            assert (sd / "switch/CloudTune/CloudTune.nro").read_bytes() == nro_v1
            assert (sd / "atmosphere/contents/42000000004E434D/exefs.nsp").read_bytes() == bg_v1

            # Scenario 8: Multi-hop HTTP 302 redirects (GitHub Releases /releases/latest/download -> tag -> CDN).
            nro_v4 = make_nro(b"CLOUDTUNE-V4-GITHUB")
            srv.files["/cdn/v0.3.4/CloudTune.nro"] = nro_v4
            srv.redirects["/releases/latest/download/latest.json"] = srv.url("/releases/download/v0.3.4/latest.json")
            srv.redirects["/releases/download/v0.3.4/latest.json"] = srv.url("/cdn/v0.3.4/latest.json")
            srv.redirects["/releases/download/v0.3.4/CloudTune.nro"] = srv.url("/cdn-hop2/CloudTune.nro")
            srv.redirects["/cdn-hop2/CloudTune.nro"] = srv.url("/cdn/v0.3.4/CloudTune.nro")
            gh_manifest = {
                "schema_version": 1,
                "channel": "stable",
                "version": "0.3.4",
                "build": 1,
                "published_utc": "2026-12-13T00:00:00Z",
                "min_version": "0.1.0",
                "notes": "GitHub Releases redirect test",
                "artifacts": [
                    {"id": "app", "path": "switch/CloudTune/CloudTune.nro",
                     "url": srv.url("/releases/download/v0.3.4/CloudTune.nro"),
                     "sha256": sha256(nro_v4), "bytes": len(nro_v4), "relaunch": True},
                    {"id": "background", "path": "atmosphere/contents/42000000004E434D/exefs.nsp",
                     "url": srv.url("/rel/exefs.nsp"), "sha256": sha256(bg_v1), "bytes": len(bg_v1),
                     "reboot_required": True},
                    {"id": "overlay", "path": "switch/.overlays/CloudTune.ovl",
                     "url": srv.url("/rel/CloudTune.ovl"), "sha256": sha256(ovl_v1), "bytes": len(ovl_v1)},
                    {"id": "toolbox", "path": "atmosphere/contents/42000000004E434D/toolbox.json",
                     "url": srv.url("/rel/toolbox.json"), "sha256": sha256(tb_v1), "bytes": len(tb_v1)},
                    {"id": "cacert", "path": "config/netease-switch/cacert.pem",
                     "url": srv.url("/rel/cacert.pem"), "sha256": sha256(ca_v1), "bytes": len(ca_v1)},
                ],
            }
            srv.files["/cdn/v0.3.4/latest.json"] = json.dumps(gh_manifest).encode()
            srv.requests.clear()
            r_gh = run_cli(binary, "--apply", str(sd), str(state),
                           srv.url("/releases/latest/download/latest.json"), "0.3.1", "1", "0")
            assert r_gh.returncode == 0 and "phase=ready_to_relaunch" in r_gh.stdout, r_gh.stdout + r_gh.stderr
            assert (sd / "switch/CloudTune/CloudTune.nro").read_bytes() == nro_v4
            assert "/releases/latest/download/latest.json" in srv.requests
            assert "/cdn/v0.3.4/latest.json" in srv.requests
            assert "/cdn/v0.3.4/CloudTune.nro" in srv.requests

            # Scenario 9: Primary manifest fails (404) -> automatic fallback manifest succeeds.
            nro_v5 = make_nro(b"v0.3.6-fallback-app")
            srv.files["/fallback/CloudTune.nro"] = nro_v5
            fb_manifest = {
                "schema_version": 1,
                "channel": "stable",
                "version": "0.3.6",
                "build": 1,
                "min_version": "0.1.0",
                "artifacts": [
                    {"id": "app", "path": "switch/CloudTune/CloudTune.nro",
                     "url": srv.url("/fallback/CloudTune.nro"),
                     "sha256": sha256(nro_v5), "bytes": len(nro_v5), "relaunch": True},
                ],
            }
            srv.files["/fallback/latest.json"] = json.dumps(fb_manifest).encode()
            srv.requests.clear()
            r_fb = run_cli(binary, "--apply", str(sd), str(state),
                           srv.url("/missing/primary/latest.json"), "0.3.5", "1", "0",
                           srv.url("/fallback/latest.json"))
            assert r_fb.returncode == 0 and "phase=ready_to_relaunch" in r_fb.stdout, r_fb.stdout + r_fb.stderr
            assert (sd / "switch/CloudTune/CloudTune.nro").read_bytes() == nro_v5
            assert "/missing/primary/latest.json" in srv.requests
            assert "/fallback/latest.json" in srv.requests

            print("All 9 end-to-end OTA scenarios passed")
    finally:
        srv.close()


if __name__ == "__main__":
    main()
