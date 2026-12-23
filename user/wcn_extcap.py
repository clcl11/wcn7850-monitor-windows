#!/usr/bin/env python3
# wcn_extcap.py - Wireshark extcap interface for the WCN7850 monitor driver (wcnmon).
#
# Install: copy wcn_extcap.py (and wcn_extcap.bat) into
#          %APPDATA%\Wireshark\extcap\, put m3_monitor.exe next to it (or set
#          the WCN_M3 environment variable to its full path).
#
# Protocol: standard Wireshark extcap CLI (interfaces / dlts / config / capture).
# Capture path: m3_monitor.exe --pipe - writes raw PCAPNG to stdout; this script
# forwards those bytes to the --fifo named pipe Wireshark created. When the
# fifo is closed (stop pressed), it sends CTRL_BREAK to m3_monitor.exe and waits
# for its clean teardown (VDEV stop -> ... -> MHI power-down).

import json
import os
import signal
import subprocess
import sys

INTERFACE = "wcnmon0"
IFACE_DISPLAY = "Qualcomm WCN7850 Monitor"
DLT_RADIOTAP = 127

CHANNELS_2G = list(range(1, 14))
CHANNELS_5G = [36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120,
               124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165]
CHANNELS_6G_PSC = [
    (5, 5975), (21, 6055), (37, 6135), (53, 6215), (69, 6295),
    (85, 6375), (101, 6455), (117, 6535), (133, 6615), (149, 6695),
    (165, 6775), (181, 6855), (197, 6935), (213, 7015),
]


def parse_args(argv):
    """Accepts both --name value and --name=value; bare --name -> flag."""
    opts = {}
    flags = set()
    i = 0
    while i < len(argv):
        a = argv[i]
        if a.startswith("--"):
            body = a[2:]
            if "=" in body:
                k, v = body.split("=", 1)
                opts[k] = v
            elif i + 1 < len(argv) and not argv[i + 1].startswith("--"):
                opts[body] = argv[i + 1]
                i += 1
            else:
                flags.add(body)
        i += 1
    return opts, flags


def emit_interfaces():
    print("extcap {version=1.0.0}{display=%s}"
          "{help=Qualcomm WCN7850 802.11 monitor capture via wcnmon}" % IFACE_DISPLAY)
    print("interface {value=%s}{display=%s}" % (INTERFACE, IFACE_DISPLAY))


def emit_dlts():
    print("dlt {number=%d}{name=IEEE802_11_RADIOTAP}{display=IEEE 802.11 Radiotap}"
          % DLT_RADIOTAP)


def emit_config():
    # arg 0: channel (2.4 / 5 / 6 GHz PSC)
    print("arg {number=0}{call=--channel}{display=Channel}"
          "{type=selector}{tooltip=Primary channel (2.4 / 5 / 6 GHz PSC)}{default=1}")
    for ch in CHANNELS_2G:
        print("value {arg=0}{value=%d}{display=%d (2.4 GHz)}" % (ch, ch))
    for ch in CHANNELS_5G:
        print("value {arg=0}{value=%d}{display=%d (5 GHz)}" % (ch, ch))
    for ch, mhz in CHANNELS_6G_PSC:
        print("value {arg=0}{value=6g:%d}{display=%d (6 GHz, %d MHz)}" % (mhz, ch, mhz))

    # arg 1: bandwidth
    print("arg {number=1}{call=--bw}{display=Bandwidth}"
          "{type=selector}{tooltip=Channel width in MHz}{default=20}")
    for bw in (20, 40, 80, 160):
        print("value {arg=1}{value=%d}{display=%d MHz}" % (bw, bw))

    # arg 2: hop list (optional)
    print("arg {number=2}{call=--hop}{display=Hop list (optional)}"
          "{type=string}{tooltip=Comma-separated channel hop list, e.g. 1,6,11,36. "
          "Overrides Channel when non-empty}{default=}")

    # arg 3: hop interval
    print("arg {number=3}{call=--hop-ms}{display=Hop interval (ms)}"
          "{type=unsigned}{tooltip=Dwell time per channel in milliseconds}{default=500}")


class StopCapture(Exception):
    pass


def find_m3():
    env = os.environ.get("WCN_M3")
    if env and os.path.isfile(env):
        return env
    here = os.path.dirname(os.path.abspath(__file__))
    for cand in (os.path.join(here, "m3_monitor.exe"),
                 os.path.join(here, "..", "m3_monitor.exe"),
                 os.path.join(here, "..", "user", "m3_monitor.exe")):
        if os.path.isfile(cand):
            return os.path.abspath(cand)
    return None


def do_capture(opts):
    fifo = opts.get("fifo")
    if not fifo:
        sys.stderr.write("wcn_extcap: --fifo is required for --capture\n")
        return 1
    exe = find_m3()
    if not exe:
        sys.stderr.write("wcn_extcap: m3_monitor.exe not found "
                         "(place it next to this script or set WCN_M3)\n")
        return 1

    # Preflight check so Wireshark gets an immediate, clear diagnostic message
    try:
        chk = subprocess.run([exe, "--check"], capture_output=True, text=True, timeout=5)
        info = json.loads((chk.stdout or "").strip() or "{}")
        if chk.returncode != 0 or info.get("status") != "ready":
            st = info.get("status", "error")
            if st == "driver_not_loaded":
                sys.stderr.write("wcn_extcap: WcnMon driver not loaded. "
                                 "Run reactivate.ps1 as Administrator first.\n")
            elif st == "busy":
                sys.stderr.write("wcn_extcap: WcnMon is busy (another capture is active).\n")
            else:
                sys.stderr.write("wcn_extcap: preflight failed (%s)\n" % (chk.stdout.strip() or chk.returncode))
            return chk.returncode or 3
    except Exception as exc:
        sys.stderr.write("wcn_extcap: preflight check error: %s\n" % exc)

    cmd = [exe, "--pipe", "-", "--duration", "0", "--watch-stdin"]
    root = os.path.dirname(os.path.dirname(os.path.abspath(exe)))
    firmware = os.path.join(root, "firmware")
    if os.path.isdir(firmware):
        cmd += ["--fw-dir", firmware]
    ch = opts.get("channel")
    if ch:
        s_ch = str(ch).strip()
        if s_ch.startswith("6g:"):
            cmd += ["--freq", s_ch[3:]]
        else:
            cmd += ["--chan", s_ch]
    bw = opts.get("bw")
    if bw:
        cmd += ["--bw", str(bw)]
    hop = (opts.get("hop") or "").strip()
    if hop:
        cmd += ["--hop", hop]
        cmd += ["--hop-ms", str(opts.get("hop-ms") or opts.get("hop_ms") or "500")]

    creationflags = 0
    if os.name == "nt":
        creationflags = getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)

    sys.stderr.write("wcn_extcap: starting %s\n" % " ".join(cmd))
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            creationflags=creationflags)

    rc = 0
    try:
        with open(fifo, "wb") as fout:
            while True:
                data = proc.stdout.read(4096)
                if not data:
                    break
                try:
                    fout.write(data)
                    fout.flush()
                except (BrokenPipeError, OSError):
                    raise StopCapture()
    except StopCapture:
        sys.stderr.write("wcn_extcap: fifo closed, stopping capture\n")
    except KeyboardInterrupt:
        pass
    finally:
        # Close stdin first so --watch-stdin triggers immediate graceful teardown
        if proc.stdin:
            try:
                proc.stdin.close()
            except Exception:
                pass
        if proc.poll() is None:
            try:
                if os.name == "nt":
                    proc.send_signal(signal.CTRL_BREAK_EVENT)
                else:
                    proc.send_signal(signal.SIGINT)
            except Exception:
                pass
            try:
                proc.wait(timeout=20)
            except Exception:
                try:
                    proc.kill()
                except Exception:
                    pass
                proc.wait()
        rc = proc.returncode if proc.returncode is not None else 0
    return rc


def main(argv):
    opts, flags = parse_args(argv)

    if "extcap-interfaces" in flags:
        emit_interfaces()
        return 0
    if "extcap-dlts" in flags:
        emit_dlts()
        return 0
    if "extcap-config" in flags:
        emit_config()
        return 0
    if "capture" in flags:
        return do_capture(opts)

    # Wireshark also probes with --extcap-interface without command; show help
    sys.stderr.write("wcn_extcap: extcap helper for wcnmon0 - "
                     "use --extcap-interfaces / --extcap-dlts / --extcap-config / --capture\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
