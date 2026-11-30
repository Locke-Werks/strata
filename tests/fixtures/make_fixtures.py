"""Generates the tiny media fixtures the tests run against.

The outputs are committed so CI needs no ffmpeg; rerun this only to change
them. Requires ffmpeg on PATH. Every file is a second or two at 64x64 so the
whole set stays small.
"""

import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE / "media"

V = ["-f", "lavfi", "-i", "testsrc2=size=64x64:rate=25:duration=2"]
A = ["-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=2"]
A2 = ["-f", "lavfi", "-i", "sine=frequency=880:sample_rate=48000:duration=2"]
X264 = ["-c:v", "libx264", "-preset", "ultrafast", "-crf", "40", "-g", "25", "-pix_fmt", "yuv420p"]
X265 = ["-c:v", "libx265", "-preset", "ultrafast", "-crf", "40", "-x265-params", "log-level=none"]
AAC = ["-c:a", "aac", "-b:a", "32k"]


def ff(*args: str) -> None:
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", *args]
    subprocess.run(cmd, check=True)


def srt(path: Path, cues: list[tuple[float, float, str]]) -> Path:
    def ts(t: float) -> str:
        ms = int(round(t * 1000))
        return f"{ms // 3600000:02}:{ms // 60000 % 60:02}:{ms // 1000 % 60:02},{ms % 1000:03}"

    lines = []
    for i, (a, b, text) in enumerate(cues, 1):
        lines += [str(i), f"{ts(a)} --> {ts(b)}", text, ""]
    path.write_text("\n".join(lines), encoding="utf-8")
    return path


def ass(path: Path) -> Path:
    path.write_text(
        "[Script Info]\nScriptType: v4.00+\n\n[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, "
        "Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, "
        "MarginR, MarginV, Encoding\n"
        "Style: Default,StrataTestFont,20,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1,1,0,2,"
        "10,10,10,1\n\n[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:00.00,0:00:01.00,Default,,0,0,0,,Hello\n",
        encoding="utf-8",
    )
    return path


def main() -> int:
    if not shutil.which("ffmpeg"):
        print("ffmpeg not on PATH", file=sys.stderr)
        return 1
    OUT.mkdir(exist_ok=True)
    tmp = OUT / "_tmp"
    tmp.mkdir(exist_ok=True)

    full = srt(tmp / "full.srt", [(0.0, 0.5, "one"), (0.5, 1.0, "two"), (1.0, 1.5, "three"), (1.5, 2.0, "four")])
    forced = srt(tmp / "forced.srt", [(1.0, 1.4, "foreign line")])
    font_ass = ass(tmp / "styled.ass")
    font = tmp / "StrataTestFont.ttf"
    font.write_bytes(b"\x00\x01\x00\x00" + b"\x00" * 60)  # stub font payload; only the attachment matters

    # ISO BMFF
    ff(*V, *A, *X264, *AAC, "-movflags", "+faststart", str(OUT / "faststart.mp4"))
    ff(*V, *A, *X264, *AAC, str(OUT / "moov_at_end.mp4"))
    ff(*V, *X265, "-tag:v", "hvc1", str(OUT / "hevc.mp4"))
    ff(*V, *A, *X264, *AAC, "-timecode", "01:00:00:00", str(OUT / "timecode.mov"))
    ff(*V, *A, *X264, *AAC, "-movflags", "frag_keyframe+empty_moov", str(OUT / "fragmented.mp4"))
    ff("-f", "lavfi", "-i", "testsrc2=size=64x64:rate=25:duration=2,setpts='PTS+if(gt(N,20),0.3/TB,0)'",
       *X264, "-fps_mode", "vfr", str(OUT / "vfr.mp4"))
    data = (OUT / "faststart.mp4").read_bytes()
    (OUT / "truncated.mp4").write_bytes(data[: len(data) * 2 // 3])

    # Matroska / WebM
    ff(*V, *A, *A2, "-i", str(full), "-i", str(forced),
       "-map", "0:v", "-map", "1:a", "-map", "2:a", "-map", "3:s", "-map", "4:s",
       *X264, *AAC, "-c:s", "srt",
       "-metadata:s:a:0", "language=eng", "-metadata:s:a:1", "language=eng", "-metadata:s:a:1", "title=Director Commentary",
       "-disposition:a:1", "comment",
       "-metadata:s:s:0", "language=eng", "-metadata:s:s:1", "language=eng", "-disposition:s:1", "forced",
       str(OUT / "multitrack.mkv"))
    ff(*V, "-i", str(font_ass), "-map", "0:v", "-map", "1:s", *X264, "-c:s", "ass",
       "-attach", str(font), "-metadata:s:t", "mimetype=font/ttf", str(OUT / "fonts.mkv"))
    ff(*V, *A, "-c:v", "libvpx-vp9", "-b:v", "50k", "-deadline", "realtime", "-c:a", "libopus", "-b:a", "16k",
       str(OUT / "basic.webm"))
    ff(*V, "-i", str(full), "-map", "0:v", "-map", "1:s", *X264, "-c:s", "srt", "-cues_to_front", "0",
       "-reserve_index_space", "0", str(OUT / "unforced_hidden.mkv"))

    # MPEG-TS
    ff(*V, *A, *X264, *AAC, "-f", "mpegts", str(OUT / "basic.ts"))
    ff(*V, *A, "-map", "0:v", "-map", "1:a", "-map", "0:v", *X264, *AAC, "-program", "title=P1:st=0:st=1",
       "-program", "title=P2:st=2", "-f", "mpegts", str(OUT / "two_programs.ts"))

    # RIFF / WAVE
    ff(*A, "-c:a", "pcm_s16le", str(OUT / "pcm16.wav"))
    ff("-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=1", "-ac", "6", "-c:a", "pcm_s24le",
       str(OUT / "surround_extensible.wav"))
    ff(*V, *A, "-c:v", "mjpeg", "-q:v", "20", "-c:a", "pcm_s16le", str(OUT / "basic.avi"))

    # FLAC
    ff(*A, "-c:a", "flac", "-metadata", "title=Strata Tone", "-metadata", "artist=Locke Werks", str(OUT / "tagged.flac"))

    shutil.rmtree(tmp)
    total = sum(p.stat().st_size for p in OUT.iterdir())
    print(f"wrote {len(list(OUT.iterdir()))} fixtures, {total // 1024} KiB")
    return 0


if __name__ == "__main__":
    sys.exit(main())
