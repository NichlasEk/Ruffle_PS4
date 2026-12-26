"""Compare rendered frames against the original port and check both aspect modes."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from scenes import movie

# SHA-256 of the 120 frame-hash lines emitted by the benchmark harness on
# 41a149b, without the trailing newline or the machine-dependent timings.
expected = {
    "alpha": "0a31d946229be3e72076e66337f4b1cb18833c40a4bcfb01d6167be7d2583520",
    "aspect": "5bec10c759581320d6d321d4cbfcdca3b5cc74cfc11118303d0f51ed7192bf3d",
    "bitmap": "b468c7c42f224abd0cb3e331826b2b897a0ec23dba63e471bcdb6b32faee25c5",
    "layers": "e89b1bb51b8985eb040b42010fb59fea0b564762d313f6d952c75a5103ff62dd",
    "linear": "ab0bd79f9b42e7ab50a68a889916fe7abb892b8dd5f2e70afd94b492a46510cc",
    "radial": "3644531efaa19a0769436aa48fb19fda80d585298b913cb8f6d74403e80420a6",
    "sprite": "319dee543a5f88a7a695c25b6199ade39b7b34ee65a268ef770d794839d2f97c",
    "stamps": "db989b9ece436a29aa83c363522a11ba39342ec019d370c788d9d37f7f506484",
    "tiles": "42b0bb6809ccf70656e9c47d39daa5d168f48790a9ba4e6eeca7d225e29d06cd",
    "tint": "9ca16e13de8d3882b0f3e8ebfec10ac1ade08e7c93dac0db8567524391b8256f",
}

binary = sys.argv[1] if len(sys.argv) > 1 else "build-linux/ruffle_linux"
env = {k: v for k, v in os.environ.items() if not k.startswith("RUFFLE_")}
with tempfile.TemporaryDirectory() as temp:
    for name, digest in expected.items():
        swf = Path(temp, name + ".swf")
        swf.write_bytes(movie(name))
        result = subprocess.run(
            [binary, swf], env=dict(env, RUFFLE_BENCH_TICKS="120", RUFFLE_BENCH_HASH="1"),
            stdout=subprocess.PIPE, check=True, timeout=30,
        )
        lines = result.stdout.splitlines()
        actual = hashlib.sha256(b"\n".join(lines[:-1])).hexdigest()
        if actual != digest:
            raise SystemExit(f"{name} frame mismatch {actual}")
        print(name, lines[-1].decode())

    for wide in (0, 1):
        shot = Path(temp, f"aspect{wide}.ppm")
        subprocess.run(
            [binary, Path(temp, "aspect.swf")], check=True, timeout=10,
            env=dict(env, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy",
                     RUFFLE_WIDESCREEN=str(wide), RUFFLE_SCREENSHOT=str(shot),
                     RUFFLE_SHOT_FRAME="4", RUFFLE_QUIT_AFTER_SHOT="1"),
        )
        pad = 0 if wide else 80
        border = bytes(pad * 3)
        row = border + bytes([221, 33, 69]) * (640 - 2 * pad) + border
        if shot.read_bytes() != b"P6\n640 360\n255\n" + row * 360:
            raise SystemExit(f"Aspect mismatch for RUFFLE_WIDESCREEN={wide}")
    print("Both aspect modes OK")
