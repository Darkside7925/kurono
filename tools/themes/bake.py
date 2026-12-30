"""Bake the six built-in Kurono scenes. Requires Python 3, Pillow and Chromium."""
import base64
import io
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

from PIL import Image

HERE = Path(__file__).resolve().parent
SCENES = ("ink", "press", "still", "signal", "sorbet", "observatory")
RENDER = """
const painters = {};
function KWALL(name, fn) { painters[name] = fn; }
async function paint(name, mode) {
    let scene = painters[name](mode);
    if (typeof scene === 'string') {
        let im = new Image();
        im.src = 'data:image/svg+xml;charset=utf-8,' + encodeURIComponent(
            scene.replace('<svg ', '<svg xmlns="http://www.w3.org/2000/svg" width="1440" height="900" '));
        await im.decode();
        scene = document.createElement('canvas');
        scene.width = 1440;
        scene.height = 900;
        scene.getContext('2d').drawImage(im, 0, 0);
    }
    document.body.textContent = scene.toDataURL('image/png');
}
"""


def bake(dest):
    browser = os.environ.get("CHROMIUM") or shutil.which("chromium") or shutil.which("google-chrome")
    if not browser:
        sys.exit("Install Chromium or set CHROMIUM to its executable to bake the theme pack")
    dest.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory() as temp:
        html = Path(temp) / "paint.html"
        cmd = [browser, "--headless", "--disable-gpu", "--disable-background-networking",
               "--user-data-dir=" + temp, "--virtual-time-budget=5000", "--dump-dom"]
        if os.geteuid() == 0:
            cmd.append("--no-sandbox")  # root builds run only the checked-in painters
        for name in SCENES:
            painter = HERE / (name + ".wall.js")
            for mode in ("light", "dark"):
                path = dest / ("W" + name[:6].upper() + mode[0].upper() + ".BGR")
                if (path.exists() and path.stat().st_size == 1440 * 900 * 3 and
                        path.stat().st_mtime > max(painter.stat().st_mtime, Path(__file__).stat().st_mtime)):
                    continue
                print("  Baking", path.name, flush=True)
                html.write_text('<!doctype html><meta charset="utf-8"><body><script>' +
                                RENDER + painter.read_text() +
                                f"\npaint('{name}','{mode}');</script>")
                proc = subprocess.run(cmd + [html.as_uri()], capture_output=True, timeout=60, check=True)
                match = re.search(rb'<body>data:image/png;base64,([A-Za-z0-9+/=]+)</body>', proc.stdout)
                if not match:
                    sys.exit("Painter failed: " + path.name + "\n" + proc.stderr.decode()[-500:])
                image = Image.open(io.BytesIO(base64.b64decode(match[1]))).convert("RGBA")
                if image.size != (1440, 900) or image.getextrema()[3] != (255, 255):
                    sys.exit("Incomplete scene: " + path.name)
                tmp = path.with_suffix(".tmp")
                tmp.write_bytes(image.convert("RGB").tobytes("raw", "BGR"))
                tmp.replace(path)


if __name__ == "__main__":
    bake(Path(sys.argv[1]))
