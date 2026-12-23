"""wcn_client.py - Minimal, crash-safe Python SDK for WCN7850 monitor driver (wcnmon).

Zero third-party dependencies. Designed for reliable automation and AI agents:
  - Always uses --check, --json-summary, and --watch-stdin for graceful teardown.
  - Provides WcnSession context manager that guarantees stock Wi-Fi restoration.

Example:
    from wcn_client import WcnClient

    wcn = WcnClient()
    with wcn.session():
        res = wcn.capture(chan=1, duration=5, out="logs/test.pcapng")
        print(res["captured_frames"], res["ok"])
"""

from __future__ import annotations

import json
import os
import subprocess
import tempfile
from contextlib import contextmanager
from pathlib import Path
from typing import Any, Dict, Iterator, List, Optional


DEFAULT_ROOT = Path(__file__).resolve().parent.parent


class WcnError(RuntimeError):
    """Raised when a driver switch or capture command fails."""


class WcnStream:
    """Live PCAPNG stream wrapper with automatic stdin-EOF graceful shutdown."""

    def __init__(self, proc: subprocess.Popen) -> None:
        self.proc = proc
        self.stdout = proc.stdout

    def close(self, timeout: float = 15.0) -> int:
        if self.proc.stdin:
            try:
                self.proc.stdin.close()
            except Exception:
                pass
        if self.proc.stdout:
            try:
                self.proc.stdout.close()
            except Exception:
                pass
        if self.proc.poll() is None:
            try:
                self.proc.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        return self.proc.returncode if self.proc.returncode is not None else 0

    def __enter__(self) -> "WcnStream":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()


class WcnClient:
    """High-level wrapper around wcnmon.sys scripts and user/m3_monitor.exe."""

    def __init__(self, root: Optional[os.PathLike | str] = None) -> None:
        self.root = Path(root) if root else DEFAULT_ROOT
        self.exe = self.root / "user" / "m3_monitor.exe"
        self.reactivate_ps1 = self.root / "reactivate.ps1"
        self.restore_ps1 = self.root / "restore_wifi.ps1"

    def _run_ps1(self, script: Path, extra_args: Optional[List[str]] = None, timeout: float = 90.0) -> int:
        cmd = [
            "powershell",
            "-NoProfile",
            "-ExecutionPolicy",
            "Bypass",
            "-File",
            str(script),
        ]
        if extra_args:
            cmd.extend(extra_args)
        cp = subprocess.run(cmd, cwd=str(self.root), timeout=timeout)
        return cp.returncode

    def check(self) -> Dict[str, Any]:
        """Fast preflight check via m3_monitor.exe --check (no firmware boot)."""
        cp = subprocess.run(
            [str(self.exe), "--check"],
            cwd=str(self.root),
            capture_output=True,
            text=True,
            timeout=5.0,
        )
        try:
            data = json.loads((cp.stdout or "").strip() or "{}")
        except json.JSONDecodeError:
            data = {"status": "error", "raw": (cp.stdout or "").strip()}
        data["exit_code"] = cp.returncode
        return data

    def activate(self, force: bool = False) -> Dict[str, Any]:
        """Idempotently switch WCN7850 to wcnmon and verify readiness."""
        args = ["-Force"] if force else None
        rc = self._run_ps1(self.reactivate_ps1, extra_args=args)
        st = self.check()
        if rc != 0 or st.get("status") != "ready":
            raise WcnError(f"Failed to activate wcnmon (rc={rc}, check={st})")
        return st

    def restore_wifi(self) -> int:
        """Idempotently restore WCN7850 to stock qcwlan Wi-Fi driver."""
        return self._run_ps1(self.restore_ps1)

    @contextmanager
    def session(self, auto_restore: bool = True, force_activate: bool = False) -> Iterator["WcnClient"]:
        """Context manager that activates wcnmon and guarantees Wi-Fi restoration."""
        self.activate(force=force_activate)
        try:
            yield self
        finally:
            if auto_restore:
                self.restore_wifi()

    def capture(
        self,
        *,
        chan: int = 1,
        freq: int = 0,
        bw: int = 20,
        duration: int = 5,
        out: str = "logs/m3_capture.pcapng",
        hop: Optional[str] = None,
        hop_ms: int = 500,
        max_pkts: int = 0,
        print_limit: int = 0,
        json_summary: Optional[str] = None,
        timeout: Optional[float] = None,
    ) -> Dict[str, Any]:
        """Run a bounded monitor capture and return the structured JSON summary."""
        out_path = Path(out)
        if not out_path.is_absolute():
            out_path = self.root / out_path
        out_path.parent.mkdir(parents=True, exist_ok=True)

        cleanup_tmp = False
        if json_summary:
            jpath = Path(json_summary)
            if not jpath.is_absolute():
                jpath = self.root / jpath
            jpath.parent.mkdir(parents=True, exist_ok=True)
        else:
            fd, tmp_name = tempfile.mkstemp(prefix="wcn_sum_", suffix=".json")
            os.close(fd)
            jpath = Path(tmp_name)
            cleanup_tmp = True

        cmd: List[str] = [str(self.exe)]
        if freq > 0:
            cmd += ["--freq", str(freq)]
        else:
            cmd += ["--chan", str(chan)]
        cmd += ["--bw", str(bw), "--duration", str(duration), "--out", str(out_path)]
        cmd += ["--print-limit", str(print_limit), "--json-summary", str(jpath)]
        if hop:
            cmd += ["--hop", hop, "--hop-ms", str(hop_ms)]
        if max_pkts > 0:
            cmd += ["--max-pkts", str(max_pkts)]

        eff_timeout = timeout if timeout is not None else max(30.0, float(duration) + 25.0)
        try:
            cp = subprocess.run(
                cmd,
                cwd=str(self.root),
                capture_output=True,
                text=True,
                timeout=eff_timeout,
            )
            summary: Dict[str, Any] = {}
            if jpath.is_file():
                try:
                    summary = json.loads(jpath.read_text(encoding="utf-8"))
                except json.JSONDecodeError:
                    summary = {}
            summary.setdefault("ok", cp.returncode == 0)
            summary["exit_code"] = cp.returncode
            summary["out_path"] = str(out_path)
            if cp.returncode != 0:
                summary["stderr"] = (cp.stderr or "").strip()
            return summary
        finally:
            if cleanup_tmp and jpath.is_file():
                try:
                    jpath.unlink()
                except OSError:
                    pass

    def stream(
        self,
        *,
        chan: int = 1,
        freq: int = 0,
        bw: int = 20,
        hop: Optional[str] = None,
        hop_ms: int = 500,
    ) -> WcnStream:
        """Start a live PCAPNG stdout stream with --watch-stdin graceful teardown."""
        cmd: List[str] = [str(self.exe), "--pipe", "-", "--duration", "0", "--watch-stdin", "--print-limit", "0"]
        if freq > 0:
            cmd += ["--freq", str(freq)]
        else:
            cmd += ["--chan", str(chan)]
        cmd += ["--bw", str(bw)]
        if hop:
            cmd += ["--hop", hop, "--hop-ms", str(hop_ms)]

        proc = subprocess.Popen(
            cmd,
            cwd=str(self.root),
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
        )
        return WcnStream(proc)
