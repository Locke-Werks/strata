"""Regenerate the sparse package logos from assets/strata.png. Needs Pillow."""
from pathlib import Path

from PIL import Image

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parents[1] / "assets" / "strata.png"
SIZES = {
    "Square44x44Logo.png": 44,
    "Square150x150Logo.png": 150,
    "StoreLogo.png": 50,
}


def main() -> None:
    out = HERE / "Assets"
    out.mkdir(exist_ok=True)
    with Image.open(SOURCE) as src:
        src = src.convert("RGBA")
        for name, size in SIZES.items():
            src.resize((size, size), Image.LANCZOS).save(out / name)


if __name__ == "__main__":
    main()
