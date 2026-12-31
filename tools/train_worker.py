"""Generate profile data from synthetic meshes, never from ZBrush's live workspace."""
from pathlib import Path
import subprocess
import sys
from test_decimate import MESHGEN, write_grid_obj, write_quad_goz


def main(folder):
    worker = folder / "train.exe"
    src = folder / "grid.obj"
    paint = folder / "paint.GoZ"
    attr = folder / "attributes.GoZ"
    dst = folder / "output.GoZ"
    write_grid_obj(src, 112)
    write_quad_goz(attr, 128, 128, with_mask=True, with_uv_seam=True)
    subprocess.run([MESHGEN, src, paint, "--levels", "1", "--amp", "0.3", "--paint", "10"], check=True)
    for mesh, percent, extra in [
        (paint, "20", ["--color", "30", "--coloredge", "30"]),
        (src, "10", []),
        (attr, "30", ["--mask", "10", "--uv", "10", "--groups", "10"]),
    ]:
        subprocess.run([worker, mesh, dst, "--threads", "8", "--percent", percent, *extra], check=True)


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
