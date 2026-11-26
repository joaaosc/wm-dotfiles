#!/usr/bin/env python3
"""Wrapper do i3status para exibir o estado do Caps Lock na barra do i3bar."""

import json
import os
import select
import signal
import subprocess
import sys


def get_runtime_dir():
    rt = os.environ.get("XDG_RUNTIME_DIR", "")
    if rt and os.access(rt, os.W_OK | os.X_OK):
        return rt
    return "/tmp"


def state_paths():
    rt = get_runtime_dir()
    uid = os.getuid()
    return (
        os.path.join(rt, f"i3-caps-guard-{uid}.state"),
        os.path.join(rt, f"i3-caps-guard-{uid}.barpid"),
    )


def read_caps_state(state_path):
    state = {"locked": 1, "caps": 0, "prompt": 0}
    try:
        with open(state_path, "r", encoding="utf-8") as f:
            for line in f:
                if "=" not in line:
                    continue
                k, v = line.strip().split("=", 1)
                if k in state:
                    state[k] = int(v)
    except (OSError, ValueError):
        pass
    return state


def build_caps_block(state_path):
    st = read_caps_state(state_path)
    if st["caps"] == 1:
        return {
            "name": "caps_lock",
            "full_text": " CAPS: ON ",
            "short_text": " CAPS: ON ",
            "color": "#ffffff",
            "background": "#cc241d",
            "border": "#fb4934",
        }
    if st["prompt"] == 1:
        return {
            "name": "caps_lock",
            "full_text": "CAPS: DESTRAVADO [y/n]",
            "short_text": "CAPS: y/n",
            "color": "#f1fa8c",
        }
    if st["locked"] == 1:
        return {
            "name": "caps_lock",
            "full_text": "CAPS: OFF [TRAVADO]",
            "short_text": "CAPS: OFF",
            "color": "#9ca3af",
        }
    return {
        "name": "caps_lock",
        "full_text": "CAPS: OFF [DESTRAVADO]",
        "short_text": "CAPS: OFF*",
        "color": "#ffb86c",
    }


def write_bar_pid(barpid_path):
    tmp = f"{barpid_path}.tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        f.write(f"{os.getpid()}\n")
    os.replace(tmp, barpid_path)


def emit_line(text):
    sys.stdout.write(text + "\n")
    sys.stdout.flush()


def main():
    state_path, barpid_path = state_paths()
    write_bar_pid(barpid_path)

    conf_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "i3status.conf")
    cmd = sys.argv[1:] if len(sys.argv) > 1 else ["i3status", "-c", conf_path]

    wake_r, wake_w = os.pipe()
    os.set_blocking(wake_r, False)
    os.set_blocking(wake_w, False)
    signal.signal(signal.SIGUSR1, lambda _sig, _frame: None)
    signal.signal(signal.SIGTERM, lambda _sig, _frame: sys.exit(0))
    signal.set_wakeup_fd(wake_w, warn_on_full_buffer=False)

    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE)
    out_fd = proc.stdout.fileno()
    os.set_blocking(out_fd, False)

    buf = bytearray()
    header_lines = 0
    emitted_first = False
    last_blocks = None

    try:
        while True:
            rlist, _, _ = select.select([out_fd, wake_r], [], [])

            if wake_r in rlist:
                while True:
                    try:
                        if not os.read(wake_r, 1024):
                            break
                    except BlockingIOError:
                        break
                if last_blocks is not None:
                    payload = [build_caps_block(state_path)] + last_blocks
                    prefix = "," if emitted_first else ""
                    emit_line(prefix + json.dumps(payload))
                    emitted_first = True

            if out_fd in rlist:
                eof = False
                while True:
                    try:
                        chunk = os.read(out_fd, 4096)
                        if not chunk:
                            eof = True
                            break
                        buf.extend(chunk)
                    except BlockingIOError:
                        break

                while b"\n" in buf:
                    raw_line, _, rest = buf.partition(b"\n")
                    buf = bytearray(rest)
                    line = raw_line.decode("utf-8", errors="replace").strip()
                    if not line:
                        continue

                    if header_lines < 2:
                        emit_line(line)
                        header_lines += 1
                        continue

                    if line.startswith(","):
                        line = line[1:].lstrip()
                    try:
                        blocks = json.loads(line)
                    except json.JSONDecodeError:
                        continue

                    if isinstance(blocks, list):
                        last_blocks = blocks
                        payload = [build_caps_block(state_path)] + last_blocks
                        prefix = "," if emitted_first else ""
                        emit_line(prefix + json.dumps(payload))
                        emitted_first = True

                if eof:
                    break
    except (BrokenPipeError, KeyboardInterrupt):
        pass
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=1)
        except subprocess.TimeoutExpired:
            proc.kill()
        try:
            os.unlink(barpid_path)
        except OSError:
            pass


if __name__ == "__main__":
    main()
