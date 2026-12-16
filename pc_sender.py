#!/usr/bin/env python3
"""PC-side sender & interactive virtual touchpad for vtouch_daemon."""

import argparse
import re
import socket
import sys
import tkinter as tk


class VTouchClient:
    def __init__(self, host: str, port: int, timeout: float = 5.0) -> None:
        self.host = host
        self.port = port
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.rfile = self.sock.makefile("r", encoding="utf-8", newline="\n")

    def send_cmd(self, line: str) -> str:
        self.sock.sendall((line.strip() + "\n").encode("utf-8"))
        resp = self.rfile.readline()
        if not resp:
            raise EOFError("Daemon closed connection")
        return resp.strip()

    def close(self) -> None:
        try:
            self.sock.sendall(b"Q\n")
        except OSError:
            pass
        try:
            self.rfile.close()
        except OSError:
            pass
        try:
            self.sock.close()
        except OSError:
            pass


def clamp01(v: float) -> float:
    return max(0.0, min(1.0, v))


def run_gui(host: str, port: int, width: int, height: int) -> int:
    client = VTouchClient(host, port)
    pong = client.send_cmd("P")
    print(f"Connected: {pong}")
    m_size = re.search(r"\bsize=(\d+)x(\d+)\b", pong)
    if m_size:
        width, height = int(m_size.group(1)), int(m_size.group(2))
    m_rot = re.search(r"\brot=(\d+)\b", pong)
    initial_rot = int(m_rot.group(1)) if m_rot and int(m_rot.group(1)) in (0, 90, 180, 270) else 0

    root = tk.Tk()
    root.title(f"VirtualTouchBridge ({host}:{port})")

    def compute_canvas_size(rot: int) -> tuple[int, int]:
        eff_w, eff_h = (height, width) if rot in (90, 270) else (width, height)
        if rot in (90, 270):
            scale = min(760 / max(1, eff_w), 420 / max(1, eff_h))
        else:
            scale = min(720 / max(1, eff_h), 420 / max(1, eff_w))
        return max(240, int(round(eff_w * scale))), max(240, int(round(eff_h * scale)))

    init_cw, init_ch = compute_canvas_size(initial_rot)
    canvas_size = {"w": init_cw, "h": init_ch, "rot": initial_rot}
    cursor = {"nx": 0.5, "ny": 0.5, "down": False}

    ctrl_bar = tk.Frame(root, padx=6, pady=4)
    ctrl_bar.pack(fill="x")
    tk.Label(ctrl_bar, text="Rotation:").pack(side="left", padx=(0, 6))
    rot_buttons: dict[int, tk.Button] = {}

    status_var = tk.StringVar(value=f"{pong} | Drag=Touch | Wheel=Scroll | WASD/Arrows+Space | Esc=Up")
    lbl = tk.Label(root, textvariable=status_var, anchor="w", padx=6, pady=2)
    lbl.pack(fill="x")

    canvas = tk.Canvas(
        root,
        width=init_cw,
        height=init_ch,
        bg="#181c24",
        highlightthickness=1,
        highlightbackground="#4a5568",
    )
    canvas.pack(padx=8, pady=(0, 8))

    dot_holder = {"id": 0}

    def redraw_canvas() -> None:
        cw = canvas_size["w"]
        ch = canvas_size["h"]
        canvas.delete("all")
        for frac in (0.25, 0.5, 0.75):
            canvas.create_line(int(cw * frac), 0, int(cw * frac), ch, fill="#283040", dash=(3, 3))
            canvas.create_line(0, int(ch * frac), cw, int(ch * frac), fill="#283040", dash=(3, 3))
        cx = int(round(cursor["nx"] * cw))
        cy = int(round(cursor["ny"] * ch))
        dot_holder["id"] = canvas.create_oval(
            cx - 6,
            cy - 6,
            cx + 6,
            cy + 6,
            fill="#f56565" if cursor["down"] else "",
            outline="#f56565" if cursor["down"] else "#63b3ed",
            width=2,
        )

    def update_rot_buttons(active_deg: int) -> None:
        for deg, btn in rot_buttons.items():
            if deg == active_deg:
                btn.config(relief="sunken", bg="#3182ce", fg="#ffffff")
            else:
                btn.config(relief="raised", bg="#edf2f7", fg="#1a202c")

    def apply_rotation_ui(deg: int) -> None:
        cw, ch = compute_canvas_size(deg)
        canvas_size["w"] = cw
        canvas_size["h"] = ch
        canvas_size["rot"] = deg
        canvas.config(width=cw, height=ch)
        redraw_canvas()
        update_rot_buttons(deg)

    def set_rotation(deg: int) -> None:
        resp = client.send_cmd(f"R {deg}")
        apply_rotation_ui(deg)
        status_var.set(f"ROT {deg}° ({canvas_size['w']}x{canvas_size['h']}): {resp}")

    for deg in (0, 90, 180, 270):
        btn = tk.Button(ctrl_bar, text=f"{deg}°", width=5, command=lambda d=deg: set_rotation(d))
        btn.pack(side="left", padx=2)
        rot_buttons[deg] = btn

    redraw_canvas()
    update_rot_buttons(initial_rot)

    def update_dot(nx: float, ny: float, down: bool) -> None:
        cx = int(round(nx * canvas_size["w"]))
        cy = int(round(ny * canvas_size["h"]))
        canvas.coords(dot_holder["id"], cx - 6, cy - 6, cx + 6, cy + 6)
        canvas.itemconfig(dot_holder["id"], fill="#f56565" if down else "", outline="#f56565" if down else "#63b3ed")

    def to_norm(event: tk.Event) -> tuple[float, float]:
        return (
            clamp01(event.x / max(1, canvas_size["w"] - 1)),
            clamp01(event.y / max(1, canvas_size["h"] - 1)),
        )

    def on_press(event: tk.Event) -> None:
        nx, ny = to_norm(event)
        cursor["nx"], cursor["ny"], cursor["down"] = nx, ny, True
        update_dot(nx, ny, True)
        client.send_cmd(f"D {nx:.4f} {ny:.4f}")
        status_var.set(f"DOWN ({nx:.3f}, {ny:.3f})")

    def on_motion(event: tk.Event) -> None:
        nx, ny = to_norm(event)
        cursor["nx"], cursor["ny"] = nx, ny
        update_dot(nx, ny, cursor["down"])
        client.send_cmd(f"M {nx:.4f} {ny:.4f}")
        if cursor["down"]:
            status_var.set(f"DRAG ({nx:.3f}, {ny:.3f})")

    def on_release(event: tk.Event) -> None:
        nx, ny = to_norm(event)
        cursor["nx"], cursor["ny"], cursor["down"] = nx, ny, False
        update_dot(nx, ny, False)
        client.send_cmd(f"U {nx:.4f} {ny:.4f}")
        status_var.set(f"UP ({nx:.3f}, {ny:.3f})")

    def on_wheel(event: tk.Event) -> None:
        delta = 1.0 if event.delta > 0 else -1.0
        client.send_cmd(f"W {delta:.2f}")
        status_var.set(f"SCROLL {delta:+.1f}")

    def on_key(event: tk.Event) -> None:
        k = event.keysym.lower()
        step = 0.02
        if k in ("up", "w"):
            cursor["ny"] = clamp01(cursor["ny"] - step)
        elif k in ("down", "s"):
            cursor["ny"] = clamp01(cursor["ny"] + step)
        elif k in ("left", "a"):
            cursor["nx"] = clamp01(cursor["nx"] - step)
        elif k in ("right", "d"):
            cursor["nx"] = clamp01(cursor["nx"] + step)
        elif k in ("space", "return"):
            client.send_cmd(f"T {cursor['nx']:.4f} {cursor['ny']:.4f} 40")
            status_var.set(f"TAP ({cursor['nx']:.3f}, {cursor['ny']:.3f})")
            return
        elif k == "escape":
            cursor["down"] = False
            client.send_cmd(f"U {cursor['nx']:.4f} {cursor['ny']:.4f}")
            update_dot(cursor["nx"], cursor["ny"], False)
            status_var.set("UP (Esc)")
            return
        else:
            return
        update_dot(cursor["nx"], cursor["ny"], cursor["down"])
        client.send_cmd(f"M {cursor['nx']:.4f} {cursor['ny']:.4f}")
        status_var.set(f"KEY MOVE ({cursor['nx']:.3f}, {cursor['ny']:.3f})")

    canvas.bind("<ButtonPress-1>", on_press)
    canvas.bind("<B1-Motion>", on_motion)
    canvas.bind("<Motion>", on_motion)
    canvas.bind("<ButtonRelease-1>", on_release)
    canvas.bind("<MouseWheel>", on_wheel)
    root.bind("<KeyPress>", on_key)

    def sync_rotation_from_daemon() -> None:
        try:
            resp = client.send_cmd("P")
        except (OSError, EOFError):
            status_var.set("Disconnected from daemon")
            return
        m = re.search(r"\brot=(\d+)\b", resp)
        if m:
            deg = int(m.group(1))
            if deg in (0, 90, 180, 270) and deg != canvas_size["rot"]:
                apply_rotation_ui(deg)
                status_var.set(f"ROT {deg}° synced from daemon: {resp}")
        root.after(500, sync_rotation_from_daemon)

    def on_close() -> None:
        client.close()
        root.destroy()

    root.protocol("WM_DELETE_WINDOW", on_close)
    root.after(500, sync_rotation_from_daemon)
    root.mainloop()
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="PC sender for VirtualTouchBridge")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=39393)
    parser.add_argument("--ping", action="store_true", help="Send P and print response")
    parser.add_argument("--rot", type=int, choices=[0, 90, 180, 270], help="Set daemon rotation")
    parser.add_argument("--tap", nargs="+", metavar="VAL", help="--tap X Y [MS]")
    parser.add_argument("--swipe", nargs="+", metavar="VAL", help="--swipe X1 Y1 X2 Y2 [STEPS] [MS]")
    parser.add_argument("--wheel", type=float, help="Send W <delta>")
    parser.add_argument("--gui", action="store_true", help="Launch interactive virtual touchpad window")
    parser.add_argument("--width", type=int, default=1080)
    parser.add_argument("--height", type=int, default=2640)
    args = parser.parse_args()

    if args.gui:
        return run_gui(args.host, args.port, args.width, args.height)

    if not any([args.ping, args.rot is not None, args.tap, args.swipe, args.wheel is not None]):
        parser.print_help()
        return 2

    client = VTouchClient(args.host, args.port)
    try:
        if args.ping:
            print(client.send_cmd("P"))
        if args.rot is not None:
            print(f"ROT {args.rot}: {client.send_cmd(f'R {args.rot}')}")
        if args.tap:
            if len(args.tap) not in (2, 3):
                print("--tap expects 2 or 3 values: X Y [MS]", file=sys.stderr)
                return 2
            nx, ny = float(args.tap[0]), float(args.tap[1])
            ms = int(args.tap[2]) if len(args.tap) == 3 else 40
            print(f"TAP ({nx}, {ny}, {ms}ms): {client.send_cmd(f'T {nx:.6f} {ny:.6f} {ms}')}")
        if args.swipe:
            if len(args.swipe) not in (4, 5, 6):
                print("--swipe expects 4..6 values: X1 Y1 X2 Y2 [STEPS] [MS]", file=sys.stderr)
                return 2
            x1, y1, x2, y2 = map(float, args.swipe[:4])
            steps = int(args.swipe[4]) if len(args.swipe) >= 5 else 10
            ms = int(args.swipe[5]) if len(args.swipe) == 6 else 120
            cmd = f"S {x1:.6f} {y1:.6f} {x2:.6f} {y2:.6f} {steps} {ms}"
            print(f"SWIPE: {client.send_cmd(cmd)}")
        if args.wheel is not None:
            print(f"WHEEL {args.wheel}: {client.send_cmd(f'W {args.wheel:.3f}')}")
    finally:
        client.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
