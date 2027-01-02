#!/usr/bin/env python3
"""Test VDP2 active-area output: python3 tools/vdp2_active_test.py CORE.

Builds the headless runner using CC (default cc). No BIOS, game or
SH toolchain is needed. With SH binutils, --check verifies the fixture
against tools/vdp2_active_bios.s.
"""
import os
import re
from functools import lru_cache
from pathlib import Path
import subprocess
import sys
import tempfile

from vdp2_slot_bios import assemble


ROOT = Path(__file__).resolve().parent.parent
# Reset vectors, padding to entry at 0x100, then the assembled program.
BIOS = bytes.fromhex("00000100061000000000010006100000").ljust(0x100, b"\0")
BIOS += bytes.fromhex(
    "d110d211e01f22018512c8018b02951fa0010009951d9019b00800099017b005"
    "00096053b0020009aff500092101e3048512c8088bfc8512c80889fc43108bf7"
    "000b000925f8000025e000008000801080d08020"
)


def run(runner, core, bios_dir, *options, set_at=None, gun_shots=None, lend=True):
    """Geometry by frame, picture by frame, and how many frames went out in
    the frontend's own buffer (None without lend: every frame is then the
    core's, and none may be a dupe)."""
    env = {key: value for key, value in os.environ.items() if not key.startswith("RUNNER_")}
    env.update(RUNNER_SYSDIR=str(bios_dir), RUNNER_FRAME_HASH="1", RUNNER_GEOMETRY="1")
    if lend:
        env.update(RUNNER_LEND="1", RUNNER_LEND_PAD="16")
    if set_at:
        env["RUNNER_SET_AT"] = set_at
    if gun_shots:
        env.update(RUNNER_LIGHTGUN="1", RUNNER_SHOTS=f"{gun_shots}:4")
    done = subprocess.run(
        [runner, core, str(bios_dir / "no-content"), "27", *options], env=env, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )
    assert done.returncode == 0, done.stderr
    log = done.stdout
    zero_copy = None
    if lend:
        zero_copy = int(re.search(r"(\d+) pushed zero-copy", done.stderr).group(1))
    geometry, frames = {}, {}
    for line in log.splitlines():
        kind, frame, *data = line.split()
        if kind == "geometry":
            assert int(frame) not in frames, f"geometry arrived after video: {line}"
            geometry[int(frame)] = (data[0], float(data[1]))
        elif kind == "frame":
            frames[int(frame)] = data
    return geometry, frames, zero_copy


@lru_cache(maxsize=None)
def red_hash(height, width=320, border=0):
    # A vertical border row changes the hash even at the right size.
    row = [0] * border + [0xF80000] * width + [0] * border
    value = 1469598103934665603
    for _ in range(height):
        for pixel in row:
            value = ((value ^ pixel) * 1099511628211) & ((1 << 64) - 1)
    return f"{value:016x}"


def check_active(result, third_height, start=1, weave=False,
                 widths=(320, 320, 320), second_height=240, up=False):
    geometry, frames, zero_copy = result
    current = None
    heights = (224, second_height, third_height)
    for frame in range(start, 27):
        mode = ((frame - 1) // 4) % 3
        width, height = widths[mode], heights[mode]
        woven = height == 480
        # The base size is the native one: 320 or 352 by a field's lines.
        base = f"{width if width <= 352 else width // 2}x{height // 2 if woven else height}"
        if up:
            # 2x doubles what the mode has not doubled already.
            width = width * 2 if width <= 352 else width
            height = height * 2 if not (mode == 2 and third_height != 256) else height
        dims = f"{width}x{height}"
        if frame in geometry:
            current, aspect = geometry[frame]
            assert abs(aspect - 4 / 3) < 1e-6, (frame, aspect)
        assert current == base, (frame, current, base)
        if frames[frame] == ["dupe"]:
            # Only a frame lent for the last picture's size, on a change.
            assert zero_copy is not None and (frame - 1) % 4 == 0, (frame, frames[frame])
            continue
        assert frames[frame][0] == dims, (frame, frames[frame], dims)
        # Weave needs the second field before all rows contain the test image,
        # and starts a frame later when the first field was a lent frame's dupe.
        if not weave or not woven or (frame - 1) % 4 > (zero_copy is not None):
            assert frames[frame][1] == red_hash(height, width), (
                frame, frames[frame]
            )
    # A picture that holds still goes out in the frontend's buffer.
    assert zero_copy is None or zero_copy > 0, zero_copy


def check_crosshair(shots, frame, height):
    path = shots / f"{frame:06d}.ppm"
    header = f"P6\n320 {height}\n255\n".encode()
    image = path.read_bytes()
    assert image.startswith(header), path
    row_size = 320 * 3
    red_row = b"\xf8\x00\x00" * 320
    pixels = image[len(header):]
    changed = [y for y in range(height)
               if pixels[y * row_size:(y + 1) * row_size] != red_row]
    assert changed == list(range(height // 2 - 1, height // 2 + 2)), (path, changed)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    if sys.argv[1] == "--check":
        assert assemble(str(ROOT / "tools/vdp2_active_bios.s")) == BIOS
        return
    core = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="vdp2-active-") as temp:
        bios_dir = Path(temp)
        image = BIOS.ljust(512 * 1024, b"\xff")
        ntsc_bios = bios_dir / "mpr-17933.bin"
        ntsc_bios.write_bytes(image)
        (bios_dir / "sega_101.bin").write_bytes(image)
        runner = bios_dir / "runner"
        subprocess.run(
            [os.getenv("CC", "cc"), "-Ilibretro-common/include", "tools/headless_runner.c",
             "-o", runner, "-ldl"], cwd=ROOT, check=True
        )
        active = "beetle_saturn_display_area=active"
        up = "beetle_saturn_internal_resolution=2x"

        def active_case(third_height, *options, **expect):
            # With and without a frontend buffer, at native size and at 2x.
            for lend in (False, True):
                check_active(run(runner, core, bios_dir, active, *options, lend=lend),
                             third_height, **expect)
                check_active(run(runner, core, bios_dir, active, up, *options, lend=lend),
                             third_height, up=True, **expect)

        active_case(240, "beetle_saturn_deinterlacer=bob")
        active_case(480, "beetle_saturn_deinterlacer=off")

        uncropped = ("beetle_saturn_initial_scanline=0", "beetle_saturn_last_scanline=239")
        geometry, frames, _ = run(runner, core, bios_dir, *uncropped)
        assert all(dims == "352x240" for dims, _ in geometry.values()), geometry
        assert frames[2][0] == frames[6][0] == "330x240", frames
        assert frames[2][1] != frames[6][1] == red_hash(240, border=5), frames

        # Switch the option while already submitting a 320x240 frame. Geometry
        # (including aspect) must change even though the video size matches.
        geometry, frames, zero_copy = run(
            runner, core, bios_dir, *uncropped, "beetle_saturn_horizontal_overscan=10",
            set_at=f"7:{active}"
        )
        assert frames[6][0] == "320x240", frames
        check_active((geometry, frames, zero_copy), 480, start=7, weave=True)

        mask = "beetle_saturn_horizontal_overscan=20"
        crop = (mask, "beetle_saturn_initial_scanline=12", "beetle_saturn_last_scanline=227")
        geometry, frames, _ = run(runner, core, bios_dir, *crop)
        assert geometry[0][0] == "332x216", geometry
        assert frames[2] == frames[6] == ["310x216", red_hash(216, 310)], frames
        active_case(480, *crop, weave=True)

        # Frames 4 and 8 are in the frontend's buffer when it lends one.
        for lend in (False, True):
            shots = bios_dir / f"gun{int(lend)}"
            shots.mkdir()
            run(runner, core, bios_dir, active, *crop, "beetle_saturn_virtuagun_crosshair=Dot",
                gun_shots=shots, lend=lend)
            check_crosshair(shots, 4, 224)
            check_crosshair(shots, 8, 240)

        active_case(256, mask, "beetle_saturn_region=Europe",
                    "beetle_saturn_initial_scanline_pal=20", "beetle_saturn_last_scanline_pal=250")
        for lend in (False, True):
            check_active(run(runner, core, bios_dir, active,
                             "beetle_saturn_horizontal_blend=enabled", lend=lend),
                         480, widths=(640, 640, 640), weave=True)

        # Replace TVMD words in the fixture's mode table: both progressive
        # modes stay at 224 lines, so only width triggers SET_GEOMETRY.
        # Repeat for 352 and 640, with 704 pixels in the interlaced mode.
        for tvmd, width in ((0x8001, 352), (0x8002, 640)):
            mixed = BIOS[:-6] + tvmd.to_bytes(2, "big") + bytes.fromhex("80d38020")
            ntsc_bios.write_bytes(mixed.ljust(512 * 1024, b"\xff"))
            for deinterlace, third_height in (("weave", 480), ("bob", 240), ("off", 480)):
                active_case(third_height, mask, f"beetle_saturn_deinterlacer={deinterlace}",
                            widths=(320, width, 704), second_height=224,
                            weave=deinterlace == "weave")
    print("VDP2 active-area geometry and picture match across all four widths, NTSC, PAL and interlace")


if __name__ == "__main__":
    main()
