#!/usr/bin/env python3
"""fbz2mp4.py: turn a recording of e5-recorder (.fbz) into an MP4, with its sound.

usage: fbz2mp4.py rec001.fbz [out.mp4] [--audio rec001.wav | --no-audio] [--scale N]

 - The sound is the recNNN.wav next to the .fbz (e5-recorder writes it when Audio is on);
   it is found by itself. --audio FILE uses another file, --no-audio leaves it out.
 - --scale N makes the picture N times bigger (nearest neighbour): small videos play
   better on phones and in browsers at 640x480.
Needs python3, numpy and ffmpeg.
"""
import os
import struct
import subprocess
import sys

try:
    import numpy as np
except ImportError:
    sys.exit("fbz2mp4: numpy is needed (pip install numpy)")


def read_fbz(path):
    with open(path, "rb") as f:
        hdr = f.read(32)
        if len(hdr) < 32 or hdr[:4] != b"FBZ1":
            sys.exit("fbz2mp4: %s is not an .fbz file" % path)
        _, w, h, frames, fps1000, nw, sw, _ = struct.unpack("<4sIIIIIII", hdr)
        data = np.frombuffer(f.read(sw * 4), dtype="<u4")
    if len(data) < sw:
        print("fbz2mp4: the file is cut short, using what is there", file=sys.stderr)
    return w, h, frames, fps1000 / 1000.0, nw, data


def frames_of(nw, data, count):
    """Every frame is a list of records 'skip, count, count words' on top of the one before."""
    cur = np.zeros(nw, dtype="<u4")        # the first frame is coded against black
    i, n = 0, len(data)
    for _ in range(count):
        if i + 2 > n:
            return
        pos = 0
        while pos < nw and i + 2 <= n:
            skip, cnt = int(data[i]), int(data[i + 1])
            i += 2
            pos += skip
            if cnt:
                cur[pos:pos + cnt] = data[i:i + cnt]
                i += cnt
                pos += cnt
        yield cur.tobytes()


def main():
    args, opts = [], {"audio": None, "no_audio": False, "scale": 1}
    a = sys.argv[1:]
    while a:
        x = a.pop(0)
        if x == "--audio" and a:
            opts["audio"] = a.pop(0)
        elif x == "--no-audio":
            opts["no_audio"] = True
        elif x == "--scale" and a:
            opts["scale"] = max(1, int(a.pop(0)))
        elif x in ("-h", "--help") or x.startswith("--"):
            print(__doc__)
            return
        else:
            args.append(x)
    if not args:
        print(__doc__)
        return
    src = args[0]
    out = args[1] if len(args) > 1 else os.path.splitext(src)[0] + ".mp4"
    w, h, frames, fps, nw, data = read_fbz(src)

    wav = None
    if not opts["no_audio"]:
        wav = opts["audio"] or os.path.splitext(src)[0] + ".wav"
        if not os.path.exists(wav):
            if opts["audio"]:
                sys.exit("fbz2mp4: no such file: %s" % wav)
            wav = None

    cmd = ["ffmpeg", "-y", "-loglevel", "error", "-f", "rawvideo", "-pix_fmt", "rgb565le",
           "-s", "%dx%d" % (w, h), "-r", "%.3f" % fps, "-i", "-"]
    if wav:
        cmd += ["-i", wav]
    cmd += ["-map", "0:v"] + (["-map", "1:a"] if wav else [])
    cmd += ["-c:v", "libx264", "-pix_fmt", "yuv420p", "-crf", "18"]
    if opts["scale"] > 1:
        cmd += ["-vf", "scale=iw*%d:ih*%d:flags=neighbor" % (opts["scale"], opts["scale"])]
    if wav:
        # the sound starts with the first picture; the shorter one is padded, the longer one
        # is cut at the end of the video
        cmd += ["-c:a", "aac", "-b:a", "128k", "-af", "apad", "-shortest"]
    cmd += ["-movflags", "+faststart", out]

    p = subprocess.Popen(cmd, stdin=subprocess.PIPE)
    n = 0
    try:
        for fr in frames_of(nw, data, frames):
            p.stdin.write(fr)
            n += 1
            if n % 50 == 0:
                print("\r%d / %d frames" % (n, frames), end="", file=sys.stderr)
        p.stdin.close()
    except BrokenPipeError:
        pass
    rc = p.wait()
    print("\r%d frames, %.2f fps%s -> %s" % (n, fps, ", with sound" if wav else "", out), file=sys.stderr)
    sys.exit(rc)


if __name__ == "__main__":
    main()
