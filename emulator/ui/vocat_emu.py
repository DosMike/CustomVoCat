#!/usr/bin/env python3
"""
ESP-VoCat Desktop Emulator GUI

Supports TWO backends with the exact same 360x360 circular VoCat shell + PortAudio UI:
  1. Hardware-level QEMU mode (--qemu <firmware.bin|.img>):
     Runs REAL, unmodified ESP32-S3 ESP-VoCat v1.2 binaries inside our patched
     qemu-system-xtensa (ST77916 QSPI Display, CST816S Touch, ES8311 Speaker,
     ES7210 Dual-Mic, I2S+GDMA Audio, LEDC Backlight, Touch Pads, GPIO43 LED).
  2. Native HAL simulator mode (default, no --qemu):
     Compiles app/src/ natively for instant (<1s) desktop iteration.
"""

import argparse
import ctypes
import math
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time

DISPLAY_W = 360
DISPLAY_H = 360
DISPLAY_R = 180
FLASH_16MB = 16 * 1024 * 1024

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent


def load_bridge_lib(qemu_mode: bool) -> ctypes.CDLL:
    lib_name = "libvocat_qemu_bridge.so" if qemu_mode else "libvocat_emu.so"
    lib_path = REPO_ROOT / "emulator" / "build" / lib_name
    if not lib_path.exists():
        raise FileNotFoundError(
            f"Bridge library not found at {lib_path}. Run 'make -C emulator' first."
        )
    lib = ctypes.CDLL(str(lib_path))
    lib.vocat_emu_init.argtypes = [ctypes.c_int]
    lib.vocat_emu_shutdown.argtypes = []
    lib.vocat_emu_step.argtypes = []
    lib.vocat_emu_copy_rgba.argtypes = [ctypes.c_void_p]
    lib.vocat_emu_set_touch.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int]
    lib.vocat_emu_set_pad.argtypes = [ctypes.c_int, ctypes.c_int]
    lib.vocat_emu_set_mic_muted.argtypes = [ctypes.c_int]
    lib.vocat_emu_inject_mic_tone.argtypes = [ctypes.c_int]
    lib.vocat_emu_get_led.restype = ctypes.c_int
    lib.vocat_emu_get_brightness.restype = ctypes.c_int
    lib.vocat_emu_get_volume.restype = ctypes.c_int
    lib.vocat_emu_get_mic_rms.restype = ctypes.c_float
    lib.vocat_emu_get_speaker_rms.restype = ctypes.c_float
    lib.vocat_emu_audio_is_active.restype = ctypes.c_int
    return lib


def prepare_flash_image(rom_path: pathlib.Path) -> tuple[pathlib.Path, pathlib.Path | None]:
    """Ensure flash image is a supported size (2/4/8/16 MB); pad to 16 MB if needed."""
    size = rom_path.stat().st_size
    if size in (2 * 1024 * 1024, 4 * 1024 * 1024, 8 * 1024 * 1024, FLASH_16MB):
        return rom_path, None
    if size > FLASH_16MB:
        raise ValueError(f"ROM '{rom_path}' is larger than 16 MB ({size} bytes)")
    tmp = pathlib.Path(tempfile.mkstemp(prefix="vocat_flash_", suffix=".img")[1])
    shutil.copy2(rom_path, tmp)
    with open(tmp, "r+b") as f:
        f.truncate(FLASH_16MB)
    return tmp, tmp


def launch_qemu(rom_path: pathlib.Path, shm_path: str, quiet: bool = False, net_port: int = 0) -> tuple[subprocess.Popen, pathlib.Path | None]:
    qemu_bin = REPO_ROOT / "qemu" / "build" / "qemu-system-xtensa"
    pc_bios = REPO_ROOT / "qemu" / "src" / "pc-bios"
    if not qemu_bin.exists():
        raise FileNotFoundError(
            f"QEMU binary not found at {qemu_bin}. Run 'make qemu-build' first."
        )

    flash_img, tmp_img = prepare_flash_image(rom_path)
    env = os.environ.copy()
    env["VOCAT_SHM_PATH"] = shm_path

    cmd = [
        str(qemu_bin),
        "-nographic",
        "-snapshot",
        "-machine", "esp32s3",
        "-m", "16M",
        "-global", "driver=ssi_psram,property=is_octal,value=true",
        "-drive", f"file={flash_img},if=mtd,format=raw",
        "-L", str(pc_bios),
        "-serial", "stdio",
        "-monitor", "none",
    ]
    if net_port > 0:
        cmd.extend(["-nic", f"user,model=open_eth,hostfwd=tcp:127.0.0.1:{net_port}-:80"])
    proc = subprocess.Popen(
        cmd,
        env=env,
        stdout=subprocess.DEVNULL if quiet else None,
        stderr=subprocess.DEVNULL if quiet else None,
    )
    return proc, tmp_img


def run_headless_hal_test() -> int:
    lib = load_bridge_lib(qemu_mode=False)
    rgba = (ctypes.c_uint8 * (DISPLAY_W * DISPLAY_H * 4))()

    lib.vocat_emu_init(0)
    lib.vocat_emu_inject_mic_tone(1)

    for _ in range(5):
        lib.vocat_emu_step()
    lib.vocat_emu_copy_rgba(rgba)

    center_off = (180 * DISPLAY_W + 180) * 4
    assert rgba[3] == 0, "Expected corner pixel outside circular mask to have alpha=0"
    assert rgba[center_off + 3] == 255, "Expected center pixel inside circle to have alpha=255"
    assert any(rgba[i] > 0 for i in range(0, len(rgba), 4)), "Expected rendered pixels in framebuffer"

    lib.vocat_emu_set_touch(1, 240, 140)
    lib.vocat_emu_step()
    lib.vocat_emu_set_touch(0, 240, 140)
    lib.vocat_emu_step()

    assert lib.vocat_emu_get_led() == 0, "Expected LED initially OFF"
    lib.vocat_emu_set_pad(1, 1)
    lib.vocat_emu_step()
    assert lib.vocat_emu_get_led() == 1, "Expected PAD 2 to toggle loopback & LED ON"
    lib.vocat_emu_set_pad(1, 0)
    lib.vocat_emu_step()

    assert lib.vocat_emu_get_mic_rms() > 0.01, "Expected synthetic mic RMS > 0.01"
    assert lib.vocat_emu_get_speaker_rms() > 0.01, "Expected speaker RMS > 0.01 during loopback"

    lib.vocat_emu_set_pad(0, 1)
    lib.vocat_emu_step()
    lib.vocat_emu_set_pad(0, 0)
    lib.vocat_emu_step()

    lib.vocat_emu_shutdown()
    print("PASS: Headless HAL VoCat emulator test")
    return 0


def run_headless_qemu_test(rom_path: pathlib.Path, duration: float, screenshot: str | None, net_port: int = 0) -> int:
    shm_path = f"/dev/shm/vocat_qemu_test_{os.getpid()}.shm"
    os.environ["VOCAT_SHM_PATH"] = shm_path
    if os.path.exists(shm_path):
        os.unlink(shm_path)

    lib = load_bridge_lib(qemu_mode=True)
    lib.vocat_emu_init(0)

    proc, tmp_img = launch_qemu(rom_path, shm_path, quiet=True, net_port=net_port)
    rgba = (ctypes.c_uint8 * (DISPLAY_W * DISPLAY_H * 4))()
    try:
        t0 = time.monotonic()
        while time.monotonic() - t0 < duration:
            lib.vocat_emu_step()
            # Exercise touch midway through
            if 1.5 < time.monotonic() - t0 < 1.8:
                lib.vocat_emu_set_touch(1, 180, 180)
            else:
                lib.vocat_emu_set_touch(0, 180, 180)
            time.sleep(0.03)

        lib.vocat_emu_copy_rgba(rgba)
        nonzero = sum(
            1 for i in range(0, len(rgba), 4)
            if rgba[i + 3] == 255 and (rgba[i] or rgba[i + 1] or rgba[i + 2])
        )
        bright = lib.vocat_emu_get_brightness()
        vol = lib.vocat_emu_get_volume()
        assert nonzero > 5000, f"Expected rendered display pixels > 5000, got {nonzero}"

        if screenshot:
            from PIL import Image
            img = Image.frombuffer("RGBA", (DISPLAY_W, DISPLAY_H), rgba, "raw", "RGBA", 0, 1)
            img.save(screenshot)
            print(f"Saved screenshot to {screenshot}")

        print(
            f"PASS: QEMU VoCat test on {rom_path.name} "
            f"(nonzero_px={nonzero}, brightness={bright}%, vol={vol}%)"
        )
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
        lib.vocat_emu_shutdown()
        if tmp_img and tmp_img.exists():
            tmp_img.unlink()
        if os.path.exists(shm_path):
            os.unlink(shm_path)


def run_gui(enable_audio: bool, qemu_rom: pathlib.Path | None, net_port: int = 0) -> int:
    import io
    import tkinter as tk
    from PIL import Image
    try:
        from PIL import ImageTk
    except ImportError:
        ImageTk = None

    def make_photo(img):
        if ImageTk is not None:
            return ImageTk.PhotoImage(img)
        buf = io.BytesIO()
        img.save(buf, format="PNG", compress_level=0)
        return tk.PhotoImage(data=buf.getvalue())

    qemu_mode = qemu_rom is not None
    qemu_proc = None
    tmp_img = None
    shm_path = os.environ.get("VOCAT_SHM_PATH", "/dev/shm/vocat_qemu.shm")

    if qemu_mode:
        os.environ["VOCAT_SHM_PATH"] = shm_path
        if os.path.exists(shm_path):
            os.unlink(shm_path)

    lib = load_bridge_lib(qemu_mode=qemu_mode)
    lib.vocat_emu_init(1 if enable_audio else 0)

    if qemu_mode:
        qemu_proc, tmp_img = launch_qemu(qemu_rom, shm_path, quiet=False, net_port=net_port)

    rgba_buf = (ctypes.c_uint8 * (DISPLAY_W * DISPLAY_H * 4))()

    root = tk.Tk()
    title = f"ESP-VoCat QEMU — {qemu_rom.name}" if qemu_mode else "ESP-VoCat HAL Simulator (360×360)"
    root.title(title)
    root.configure(bg="#11141c")
    root.resizable(False, False)

    CANVAS_W = 460
    CANVAS_H = 470
    CX = CANVAS_W // 2
    CY = 250
    DISP_X0 = CX - DISPLAY_R
    DISP_Y0 = CY - DISPLAY_R

    canvas = tk.Canvas(root, width=CANVAS_W, height=CANVAS_H, bg="#11141c", highlightthickness=0)
    canvas.pack(padx=12, pady=(10, 4))

    # Cat ears + circular housing bezel
    canvas.create_polygon(88, 130, 108, 22, 200, 74, fill="#222736", outline="#363e54", width=3, smooth=True)
    canvas.create_polygon(372, 130, 352, 22, 260, 74, fill="#222736", outline="#363e54", width=3, smooth=True)
    canvas.create_polygon(108, 114, 120, 48, 178, 82, fill="#191d28", outline="")
    canvas.create_polygon(352, 114, 340, 48, 282, 82, fill="#191d28", outline="")

    bezel_r = DISPLAY_R + 24
    canvas.create_oval(CX - bezel_r, CY - bezel_r, CX + bezel_r, CY + bezel_r,
                       fill="#1d2230", outline="#39425a", width=3)
    rim_r = DISPLAY_R + 4
    canvas.create_oval(CX - rim_r, CY - rim_r, CX + rim_r, CY + rim_r,
                       fill="#090b10", outline="#485370", width=2)

    led_item = canvas.create_oval(CX - 6, CY - bezel_r + 7, CX + 6, CY - bezel_r + 19,
                                  fill="#1c2a22", outline="#304238", width=1)

    init_img = Image.new("RGBA", (DISPLAY_W, DISPLAY_H), (0, 0, 0, 0))
    photo_ref = make_photo(init_img)
    disp_item = canvas.create_image(DISP_X0, DISP_Y0, anchor=tk.NW, image=photo_ref)

    def canvas_to_display(event):
        dx = event.x - DISP_X0
        dy = event.y - DISP_Y0
        dist = math.hypot(dx - DISPLAY_R, dy - DISPLAY_R)
        return dx, dy, dist <= DISPLAY_R

    def on_mouse_down(event):
        x, y, inside = canvas_to_display(event)
        if inside:
            lib.vocat_emu_set_touch(1, int(x), int(y))

    def on_mouse_drag(event):
        x, y, inside = canvas_to_display(event)
        if inside:
            lib.vocat_emu_set_touch(1, int(x), int(y))

    def on_mouse_up(event):
        x, y, _ = canvas_to_display(event)
        lib.vocat_emu_set_touch(0, int(x), int(y))

    canvas.bind("<ButtonPress-1>", on_mouse_down)
    canvas.bind("<B1-Motion>", on_mouse_drag)
    canvas.bind("<ButtonRelease-1>", on_mouse_up)

    ctrl_frame = tk.Frame(root, bg="#11141c")
    ctrl_frame.pack(fill=tk.X, padx=16, pady=6)

    pad1_btn = tk.Button(ctrl_frame, text="Touch Pad 1 [1]\n(CH6 / GPIO6)", bg="#252c3f", fg="#e6eefc",
                         activebackground="#3a4c70", activeforeground="#ffffff", relief=tk.FLAT,
                         padx=12, pady=6)
    pad1_btn.pack(side=tk.LEFT, expand=True, fill=tk.X, padx=(0, 6))
    pad1_btn.bind("<ButtonPress-1>", lambda _e: lib.vocat_emu_set_pad(0, 1))
    pad1_btn.bind("<ButtonRelease-1>", lambda _e: lib.vocat_emu_set_pad(0, 0))

    pad2_btn = tk.Button(ctrl_frame, text="Touch Pad 2 [2]\n(CH7 / GPIO7)", bg="#252c3f", fg="#e6eefc",
                         activebackground="#2f6650", activeforeground="#ffffff", relief=tk.FLAT,
                         padx=12, pady=6)
    pad2_btn.pack(side=tk.LEFT, expand=True, fill=tk.X, padx=(6, 0))
    pad2_btn.bind("<ButtonPress-1>", lambda _e: lib.vocat_emu_set_pad(1, 1))
    pad2_btn.bind("<ButtonRelease-1>", lambda _e: lib.vocat_emu_set_pad(1, 0))

    root.bind("<KeyPress-1>", lambda _e: lib.vocat_emu_set_pad(0, 1))
    root.bind("<KeyRelease-1>", lambda _e: lib.vocat_emu_set_pad(0, 0))
    root.bind("<KeyPress-2>", lambda _e: lib.vocat_emu_set_pad(1, 1))
    root.bind("<KeyRelease-2>", lambda _e: lib.vocat_emu_set_pad(1, 0))

    audio_frame = tk.Frame(root, bg="#171b26", padx=12, pady=8)
    audio_frame.pack(fill=tk.X, padx=16, pady=(4, 12))

    mic_mute_var = tk.IntVar(value=0)
    mic_tone_var = tk.IntVar(value=0)

    toggles = tk.Frame(audio_frame, bg="#171b26")
    toggles.pack(fill=tk.X)

    tk.Checkbutton(
        toggles, text="Mute Mic", variable=mic_mute_var,
        command=lambda: lib.vocat_emu_set_mic_muted(mic_mute_var.get()),
        bg="#171b26", fg="#cdd8ee", selectcolor="#252c3f",
        activebackground="#171b26", activeforeground="#ffffff"
    ).pack(side=tk.LEFT)

    tk.Checkbutton(
        toggles, text="Inject 440Hz Mic Test", variable=mic_tone_var,
        command=lambda: lib.vocat_emu_inject_mic_tone(mic_tone_var.get()),
        bg="#171b26", fg="#cdd8ee", selectcolor="#252c3f",
        activebackground="#171b26", activeforeground="#ffffff"
    ).pack(side=tk.LEFT, padx=(12, 0))

    mode_tag = "QEMU + PortAudio" if (qemu_mode and lib.vocat_emu_audio_is_active()) else (
        "QEMU" if qemu_mode else ("PortAudio OK" if lib.vocat_emu_audio_is_active() else "Audio Stub")
    )
    tk.Label(toggles, text=mode_tag, bg="#171b26",
             fg="#68e39a" if lib.vocat_emu_audio_is_active() else "#f5b851",
             font=("monospace", 9)).pack(side=tk.RIGHT)

    meters = tk.Canvas(audio_frame, width=404, height=34, bg="#171b26", highlightthickness=0)
    meters.pack(pady=(6, 2))
    meters.create_text(2, 9, anchor=tk.W, text="MIC", fill="#9aa8c7", font=("monospace", 9))
    meters.create_rectangle(36, 4, 400, 14, fill="#0e1118", outline="#283044")
    mic_bar = meters.create_rectangle(36, 4, 36, 14, fill="#4be0ff", outline="")

    meters.create_text(2, 26, anchor=tk.W, text="SPK", fill="#9aa8c7", font=("monospace", 9))
    meters.create_rectangle(36, 21, 400, 31, fill="#0e1118", outline="#283044")
    spk_bar = meters.create_rectangle(36, 21, 36, 31, fill="#68f09c", outline="")

    info_lbl = tk.Label(audio_frame, text="", bg="#171b26", fg="#8c9ab8", font=("monospace", 9))
    info_lbl.pack(anchor=tk.W, pady=(2, 0))

    running = True

    def on_close():
        nonlocal running
        running = False
        if qemu_proc is not None:
            qemu_proc.terminate()
            try:
                qemu_proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                qemu_proc.kill()
        lib.vocat_emu_shutdown()
        if tmp_img and tmp_img.exists():
            tmp_img.unlink()
        root.destroy()

    root.protocol("WM_DELETE_WINDOW", on_close)

    def tick():
        nonlocal photo_ref
        if not running:
            return
        lib.vocat_emu_step()
        lib.vocat_emu_copy_rgba(rgba_buf)

        img = Image.frombuffer("RGBA", (DISPLAY_W, DISPLAY_H), rgba_buf, "raw", "RGBA", 0, 1)
        photo_ref = make_photo(img)
        canvas.itemconfig(disp_item, image=photo_ref)

        led_on = lib.vocat_emu_get_led() != 0
        canvas.itemconfig(led_item, fill="#3cff7a" if led_on else "#1c2a22",
                          outline="#9bffbc" if led_on else "#304238")

        mic_rms = min(1.0, lib.vocat_emu_get_mic_rms() * 4.0)
        spk_rms = min(1.0, lib.vocat_emu_get_speaker_rms() * 4.0)
        meters.coords(mic_bar, 36, 4, 36 + int(mic_rms * 364), 14)
        meters.coords(spk_bar, 36, 21, 36 + int(spk_rms * 364), 31)

        info_lbl.config(
            text=f"LCD Brightness: {lib.vocat_emu_get_brightness():3d}%  |  "
                 f"Speaker Vol: {lib.vocat_emu_get_volume():3d}%  |  "
                 f"LED: {'ON ' if led_on else 'OFF'}"
        )

        root.after(33, tick)

    root.after(10, tick)
    root.mainloop()
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="ESP-VoCat Desktop Emulator")
    parser.add_argument("--qemu", type=pathlib.Path, default=None,
                        help="Boot an ESP32-S3 .bin/.img firmware inside ESP-VoCat QEMU")
    parser.add_argument("--headless-test", action="store_true",
                        help="Run non-interactive smoke test and exit")
    parser.add_argument("--duration", type=float, default=4.0,
                        help="Seconds to run headless QEMU test (default: 4.0)")
    parser.add_argument("--screenshot", type=str, default=None,
                        help="Optional PNG output path for headless QEMU test")
    parser.add_argument("--no-audio", action="store_true",
                        help="Disable host PortAudio stream")
    parser.add_argument("--net-port", type=int, default=0,
                        help="Enable QEMU OpenCores Ethernet (SLIRP) forwarding localhost:<port> -> guest:80")
    args = parser.parse_args()

    if args.headless_test:
        if args.qemu:
            return run_headless_qemu_test(args.qemu.resolve(), args.duration, args.screenshot, args.net_port)
        return run_headless_hal_test()

    rom = args.qemu.resolve() if args.qemu else None
    return run_gui(enable_audio=not args.no_audio, qemu_rom=rom, net_port=args.net_port)


if __name__ == "__main__":
    sys.exit(main())
