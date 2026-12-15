#!/usr/bin/env python3
"""Xbox One TV tuner on Windows: scan, watch, record.

SPDX-License-Identifier: GPL-2.0-only
"""
import argparse
import collections
import json
import os
import shutil
import socket
import subprocess
import sys
import time
from http.server import BaseHTTPRequestHandler, HTTPServer

from xbtv.device import XboxTuner
from xbtv.ts import Packetizer, ProgramFilter, Sections, parse_pat, parse_sdt, pid_of, pmt_content

RADIO_TYPES = (0x02, 0x07, 0x0A)  # SDT service_type: radio
CHANNELS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "channels.json")


def log(msg):
    print(msg, file=sys.stderr, flush=True)


def italian_frequencies():
    """(channel, frequency in Hz, bandwidth in MHz): VHF III and UHF up to channel 48."""
    for ch in range(5, 13):
        yield ch, 177500000 + (ch - 5) * 7000000, 7
    for ch in range(21, 49):
        yield ch, 474000000 + (ch - 21) * 8000000, 8


def read_services(tuner, seconds=4.0):
    """[(service_id, (name, type, scrambled), (has audio, has video) or None)]"""
    stream = tuner.start_stream()
    packetizer, pat_s, sdt_s = Packetizer(), Sections(), Sections()
    pat, sdt, content, pmts, count = {}, {}, {}, {}, 0
    deadline = time.monotonic() + seconds
    try:
        while time.monotonic() < deadline and not (
                pat and set(pat) <= set(sdt) and set(pat) <= set(content)):
            for p in packetizer.feed(stream.read(0.2)):
                count += 1
                pid = pid_of(p)
                if pid == 0:
                    for s in pat_s.feed(p):
                        if s[0] == 0:
                            pat.update(parse_pat(s))
                            for pmt_pid in pat.values():
                                pmts.setdefault(pmt_pid, Sections())
                elif pid == 0x11:
                    for s in sdt_s.feed(p):
                        if s[0] == 0x42:
                            sdt.update(parse_sdt(s))
                elif pid in pmts:
                    for s in pmts[pid].feed(p):
                        if s[0] == 2:
                            content[s[3] << 8 | s[4]] = pmt_content(s)
    finally:
        tuner.stop_stream()
    if not count:
        log("  warning: locked, but no data from the device")
    # Many services pointing to the very same audio+video streams are placeholders: a
    # still card and silent audio, the real content comes over the internet (HbbTV).
    shared = collections.Counter(c[2] for c in content.values())
    for sid, (audio, video, pids) in content.items():
        content[sid] = (audio and not (video and shared[pids] >= 4), video)
    return [(sid, sdt.get(sid, ("Service %d" % sid, 0, False)), content.get(sid)) for sid in pat]


def is_radio(c):
    """Pure radio, or "visual radio" recognisable by its name."""
    if c.get("audio") is False:
        return False
    return c["type"] in RADIO_TYPES or c.get("video") is False or "radio" in c["name"].casefold()


def cmd_info(tuner, args):
    log("The device works.")


def cmd_scan(tuner, args):
    found = []
    systems = [args.system] if args.system else ["T", "T2"]
    for ch, freq, bw in italian_frequencies():
        for system in systems:
            log("channel %2d  %.1f MHz  DVB-%s ..." % (ch, freq / 1e6, system))
            if not tuner.tune(freq, bw, system):
                continue
            services = read_services(tuner)
            cnr = tuner.demod.cnr(system)  # right after the lock the value is not valid yet
            log("  LOCKED  signal %d%%  SNR %s" % (
                tuner.demod.signal(), "%.1f dB" % cnr if cnr is not None else "?"))
            if not services:
                log("    no readable service (reception disturbed or too weak)")
            for sid, (name, stype, scrambled), content in services:
                log("    %-30s %s" % (name, "(encrypted)" if scrambled else ""))
                found.append(dict(name=name, sid=sid, channel=ch, freq=freq, bw=bw,
                                  system=system, plp=0, type=stype, scrambled=scrambled))
                if content:
                    found[-1].update(audio=content[0], video=content[1])
            break
    with open(CHANNELS, "w", encoding="utf-8") as f:
        json.dump(found, f, indent=1, ensure_ascii=False)
    log("%d services saved to %s" % (len(found), CHANNELS))


def load_channels():
    if not os.path.exists(CHANNELS):
        sys.exit("No channel list: run  python xbtv.py scan  first")
    with open(CHANNELS, encoding="utf-8") as f:
        return json.load(f)


def find_channel(name):
    channels = load_channels()
    want = name.casefold()
    for test in (lambda c: c["name"].casefold() == want, lambda c: want in c["name"].casefold()):
        for c in channels:
            if test(c):
                return c
    sys.exit("Channel not found: %s (see  python xbtv.py list)" % name)


def pump(tuner, write, program=None):
    """Copy the TS from the tuner to write() until interrupted."""
    stream = tuner.start_stream()
    packetizer = Packetizer()
    flt = ProgramFilter(program) if program is not None else None
    silent = time.monotonic()
    try:
        while True:
            packets = packetizer.feed(stream.read(0.5))
            if packets:
                silent = time.monotonic()
                if flt:
                    packets = flt.filter(packets)
                if packets:
                    write(packets)
            elif time.monotonic() - silent > 5:
                raise OSError("no data from the tuner for 5 seconds")
    finally:
        tuner.stop_stream()


def tune_or_exit(tuner, freq, bw, system, plp):
    if not tuner.tune(freq, bw, system, plp):
        sys.exit("No signal locked on %.1f MHz DVB-%s" % (freq / 1e6, system))


def feed_process(tuner, c, command):
    """Tune to channel c and pipe its TS into the stdin of command."""
    tune_or_exit(tuner, c["freq"], c["bw"], c["system"], c["plp"])
    proc = subprocess.Popen(command, stdin=subprocess.PIPE)
    try:
        pump(tuner, lambda pk: proc.stdin.write(b"".join(pk)), c["sid"])
    except OSError:
        if proc.poll() is None:
            raise
    finally:
        try:
            proc.stdin.close()  # end of stream: ffmpeg closes the file properly
            proc.wait(5)
        except (OSError, subprocess.TimeoutExpired):
            proc.kill()


def play_channel(tuner, c, audio_only, record=None):
    if c.get("audio") is False and audio_only:
        sys.exit("%s carries no audio in the TV signal (internet/HbbTV only)" % c["name"])
    tool = "ffmpeg" if record else "ffplay"
    exe = shutil.which(tool) or sys.exit(tool + " not found in PATH")
    if record:
        command = [exe, "-loglevel", "error", "-y", "-i", "pipe:0", "-vn", record]
        log("recording the audio of %s to %s, Ctrl+C to stop" % (c["name"], record))
    else:
        command = [exe, "-loglevel", "error", "-fflags", "nobuffer"]
        if audio_only:
            # smaller probesize: at 150 kbit/s the default analysis delays the start by 6-8 s
            command += ["-probesize", "32768", "-vn", "-nodisp", "-nostats"]
            log("listening to %s, Ctrl+C to stop" % c["name"])
        else:
            command += ["-window_title", c["name"]]
        command += ["-i", "pipe:0"]
    feed_process(tuner, c, command)


def cmd_play(tuner, args):
    c = find_channel(args.name)
    play_channel(tuner, c, audio_only=c.get("video") is False or c["type"] in RADIO_TYPES
                 and not c.get("video"))


def cmd_radio(tuner, args):
    play_channel(tuner, find_channel(args.name), audio_only=True, record=args.record)


def list_radios():
    seen = set()
    for c in load_channels():
        if is_radio(c) and not c["scrambled"] and c["name"] not in seen:
            seen.add(c["name"])
            print("%-30s ch %2d%s" % (c["name"], c["channel"], "  (with video)" if c.get("video") else ""))


def cmd_stream(tuner, args):
    """Send the TS to udp://host:port, to a file or to stdout (-)."""
    if args.channel:
        c = find_channel(args.channel)
        freq, bw, system, plp, program = c["freq"], c["bw"], c["system"], c["plp"], c["sid"]
    elif args.freq:
        freq, bw, system, plp = int(args.freq * 1e6), args.bw, args.system or "T", args.plp
        program = None
    else:
        sys.exit("give --channel or --freq")
    tune_or_exit(tuner, freq, bw, system, plp)
    if args.output.startswith("udp://"):
        host, port = args.output[6:].rsplit(":", 1)
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

        def write(packets):
            for i in range(0, len(packets), 7):
                sock.sendto(b"".join(packets[i:i + 7]), (host, int(port)))
    else:
        out = sys.stdout.buffer if args.output == "-" else open(args.output, "wb")

        def write(packets):
            out.write(b"".join(packets))
    log("streaming, Ctrl+C to stop")
    pump(tuner, write, program)


def cmd_serve(tuner, args):
    """Local HTTP server with an M3U playlist (VLC, Kodi, IPTV players)."""
    channels = load_channels()
    base = "http://127.0.0.1:%d" % args.port

    class Handler(BaseHTTPRequestHandler):
        timeout = 10

        def do_GET(self):
            if self.path == "/playlist.m3u":
                body = "#EXTM3U\n" + "".join(
                    '#EXTINF:-1 group-title="%s"%s,%s\n%s/ch/%d\n' % (
                        "Radio" if is_radio(c) else "TV", ' radio="true"' if is_radio(c) else "",
                        c["name"], base, i)
                    for i, c in enumerate(channels))
                self.send_response(200)
                self.send_header("Content-Type", "audio/x-mpegurl; charset=utf-8")
                self.end_headers()
                self.wfile.write(body.encode())
                return
            try:
                c = channels[int(self.path.removeprefix("/ch/"))]
            except (ValueError, IndexError):
                return self.send_error(404)
            if not tuner.tune(c["freq"], c["bw"], c["system"], c["plp"]):
                return self.send_error(503, "signal not locked")
            self.send_response(200)
            self.send_header("Content-Type", "video/mp2t")
            self.end_headers()
            log("on air: " + c["name"])
            try:
                pump(tuner, lambda pk: self.wfile.write(b"".join(pk)), c["sid"])
            except OSError as e:
                log("stream ended: %s" % e)

    log("playlist: %s/playlist.m3u  (one channel at a time, Ctrl+C to stop)" % base)
    HTTPServer(("127.0.0.1", args.port), Handler).serve_forever()


def main():
    ap = argparse.ArgumentParser(description="Xbox One TV tuner (045e:02d5) for Windows")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("info", help="initialise the device and check the chips")
    p = sub.add_parser("scan", help="look for DVB-T/T2 channels")
    p.add_argument("--system", choices=["T", "T2"])
    sub.add_parser("list", help="show the channels found")
    p = sub.add_parser("play", help="watch a channel with ffplay")
    p.add_argument("name")
    p = sub.add_parser("radio", help="listen to a radio station (no name: list them)")
    p.add_argument("name", nargs="?")
    p.add_argument("--record", metavar="FILE", help="save the audio (.mp3, .wav, .m4a...)")
    p = sub.add_parser("stream",help="send the TS to udp://, a file or stdout")
    p.add_argument("output")
    p.add_argument("--channel")
    p.add_argument("--freq", type=float, help="MHz (whole multiplex)")
    p.add_argument("--bw", type=int, default=8, choices=[6, 7, 8])
    p.add_argument("--system", choices=["T", "T2", "C"])
    p.add_argument("--plp", type=int, default=0)
    p = sub.add_parser("serve", help="HTTP server with an M3U playlist")
    p.add_argument("--port", type=int, default=8554)
    args = ap.parse_args()

    if args.cmd == "list":
        for c in load_channels():
            print("%-30s ch %2d DVB-%-2s %s" % (c["name"], c["channel"], c["system"],
                                              "(encrypted)" if c["scrambled"] else ""))
        return
    if args.cmd == "radio" and not args.name:
        return list_radios()
    try:
        tuner = XboxTuner(log=log)
    except OSError as e:
        sys.exit(str(e))
    try:
        globals()["cmd_" + args.cmd](tuner, args)
    except KeyboardInterrupt:
        pass
    except OSError as e:
        sys.exit(str(e))
    finally:
        tuner.close()


if __name__ == "__main__":
    main()
