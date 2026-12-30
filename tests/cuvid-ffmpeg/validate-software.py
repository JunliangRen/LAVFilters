"""Check YADIF timestamps with software decoding and generated FFV1/H.264 video.

Run with Python 3, FFmpeg with libx264 and ffprobe on PATH. Build graph-regression with
tests/cuvid-ffmpeg/build.cmd for the same architecture as the filter package.
Run python validate-software.py PACKAGE GRAPH-REGRESSION.EXE NEW-OUTPUT-DIR
"""
import json
from pathlib import Path
import subprocess
import sys


def main(package, harness, output):
    output.mkdir(parents=True, exist_ok=False)
    mixed = output / "mixed.mkv"
    vfr = output / "variable.mov"
    source = ["ffmpeg", "-nostdin", "-v", "error", "-f", "lavfi", "-i"]
    codec = ["-an", "-c:v", "ffv1", "-level", "3", "-g", "1", "-threads", "1", "-pix_fmt", "yuv420p"]
    # Alternate a top-field-first picture and a progressive picture at 25 Hz.
    subprocess.run(source + ["testsrc2=size=320x240:rate=25:duration=4", "-filter_complex",
        "[0:v]split[a][b];[a]select='not(mod(n,2))',setfield=tff[i];"
        "[b]select='mod(n,2)',setfield=prog[p];[i][p]interleave=duration=longest,settb=1/25",
        "-r", "25"] + codec + [mixed], check=True)
    # MOV preserves individual sample durations. Set the last duration explicitly.
    subprocess.run(source + ["testsrc2=size=320x240:rate=50:duration=4", "-vf",
        "tinterlace=interleave_top,settb=1/100,setpts='8*floor(N/2)+6*mod(N,2)'",
        "-enc_time_base", "1:100", "-fps_mode", "passthrough", "-field_order", "tt",
        "-video_track_timescale", "1000", "-bsf:v", "setts=duration='if(mod(N,2),2,6)'"]
        + codec + [vfr], check=True)
    # LAV reconstructs the H.264 picture stop when the decoder omits it.
    avc = output / "interlaced.mkv"
    subprocess.run(source + ["testsrc2=size=320x240:rate=50:duration=4", "-an", "-vf",
        "tinterlace=interleave_top", "-flags", "+ilme+ildct", "-field_order", "tt",
        "-c:v", "libx264", "-x264-params", "tff=1:bframes=0:keyint=25:scenecut=0",
        "-crf", "17", "-threads", "1", "-pix_fmt", "yuv420p", avc], check=True)
    # Alternate 80 and 40 ms in presentation order, with and without B pictures.
    variable_avc = [output / "variable-ip.mp4", output / "variable-ibp.mp4"]
    for clip, bframes in zip(variable_avc, (0, 2)):
        subprocess.run(source + ["testsrc2=size=320x240:rate=50:duration=4", "-an", "-vf",
            "tinterlace=interleave_top,settb=1/25,setpts='3*floor(N/2)+2*mod(N,2)'",
            "-enc_time_base", "1:25", "-fps_mode", "passthrough", "-field_order", "tt",
            "-c:v", "libx264", "-x264-params", f"tff=1:bframes={bframes}:b-adapt=0:keyint=25:scenecut=0",
            "-crf", "17", "-threads", "1", "-pix_fmt", "yuv420p", "-video_track_timescale", "1000", clip],
            check=True)
    errors = []
    for clip in (mixed, vfr, avc, *variable_avc):
        probe = subprocess.check_output(["ffprobe", "-v", "error", "-select_streams", "v:0",
            "-show_entries", "frame=pts_time,duration_time,interlaced_frame,pict_type:stream=duration",
            "-of", "json", clip])
        info = json.loads(probe)
        frames = info["frames"]
        starts = [round(float(f["pts_time"]) * 1000) for f in frames]
        if clip in variable_avc:
            if any(f["pict_type"] == "B" for f in frames) != (clip == variable_avc[1]):
                raise RuntimeError(f"Unexpected B-picture configuration in {clip.name}")
            # MP4 packet durations may follow decode order. Compare display times.
            ends = starts[1:] + [round(float(info["streams"][0]["duration"]) * 1000)]
            spans = [end - start for start, end in zip(starts, ends)]
        else:
            spans = [round(float(f["duration_time"]) * 1000) for f in frames]
        source_time = list(zip(starts, spans, (f["interlaced_frame"] for f in frames)))
        if clip == vfr:
            expected = [(80*(n//2)+60*(n%2), 60-40*(n%2), 1) for n in range(100)]
        elif clip in variable_avc:
            expected = [(120*(n//2)+80*(n%2), 80-40*(n%2), 1) for n in range(100)]
        else:
            expected = [(40*n, 40, 1-n%2 if clip == mixed else 1) for n in range(100)]
        if source_time != expected:
            raise RuntimeError(f"FFmpeg produced unexpected field flags or timestamps in {clip.name}")
        modes = ["force-yadif", "force-yadif-single"] if clip == vfr else ["auto-yadif"]
        if clip in variable_avc:
            modes.append("force-yadif-single")
        for mode in modes:
            report = output / f"{clip.stem}-{mode}.json"
            subprocess.run([harness, package, clip, "8", "1", report, "YV12", "0", mode, "software"], check=True)
            durations = []
            for _, ms, interlaced in expected:
                count = 2 if interlaced and mode != "force-yadif-single" else 1
                durations.extend([ms * 10000 // count] * count)
            segments = {s["name"]: s for s in json.loads(report.read_bytes())["segments"]}
            for name in ("whole-file", "whole-replay"):
                samples = segments[name]["frame_data"]
                label = f"{clip.name} {mode} {name}"
                if clip in (mixed, avc) and {f["avg_duration"] for f in samples} != {200000}:
                    errors.append(f"{label} expected a constant nominal output rate of 50 Hz")
                if len(samples) != len(durations):
                    errors.append(f"{label} received {len(samples)} samples, expected {len(durations)}")
                    continue
                start = 0
                for index, (frame, duration) in enumerate(zip(samples, durations)):
                    actual = frame["start"], frame["stop"]
                    if actual != (start, start + duration):
                        errors.append(f"{label} sample {index} got {actual}, expected {(start, start+duration)}")
                        break
                    start += duration
    if errors:
        raise SystemExit("\n".join(errors))
    print("PASS mixed field flags and variable sample durations")


if __name__ == "__main__":
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    main(*(Path(arg).resolve() for arg in sys.argv[1:]))
