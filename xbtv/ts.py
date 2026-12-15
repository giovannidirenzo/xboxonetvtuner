"""MPEG transport stream: synchronisation, PSI/SI tables, single channel filter.

SPDX-License-Identifier: GPL-2.0-only
"""


def crc32_mpeg(data):
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte << 24
        for _ in range(8):
            crc = (crc << 1 ^ 0x04C11DB7 if crc & 0x80000000 else crc << 1) & 0xFFFFFFFF
    return crc


class Packetizer:
    """Rebuilds aligned 188 byte packets."""

    def __init__(self):
        self.buf = bytearray()

    def feed(self, data):
        b = self.buf
        b += data
        i, out = 0, []
        while len(b) - i >= 188:
            if b[i] == 0x47 and (len(b) - i == 188 or b[i + 188] == 0x47):
                out.append(bytes(b[i:i + 188]))
                i += 188
            else:
                i += 1
        del b[:i]
        return out


def pid_of(p):
    return (p[1] & 0x1F) << 8 | p[2]


def _payload(p):
    if p[1] & 0x80 or not p[3] & 0x10:
        return b""
    start = 4 + (1 + p[4] if p[3] & 0x20 else 0)
    return p[start:]


class Sections:
    """Reassembles the PSI sections of a PID; returns only those with a valid CRC."""

    def __init__(self):
        self.buf = None

    def feed(self, packet):
        data = _payload(packet)
        if not data:
            return []
        out = []
        if packet[1] & 0x40:
            ptr = data[0]
            if self.buf is not None:
                self.buf += data[1:1 + ptr]
                out += self._extract()
            self.buf = bytearray(data[1 + ptr:])
        elif self.buf is not None:
            self.buf += data
        return out + self._extract()

    def _extract(self):
        out = []
        while self.buf and len(self.buf) >= 3 and self.buf[0] != 0xFF:
            n = 3 + ((self.buf[1] & 0x0F) << 8 | self.buf[2])
            if len(self.buf) < n:
                break
            section = bytes(self.buf[:n])
            del self.buf[:n]
            if n >= 12 and crc32_mpeg(section) == 0:
                out.append(section)
        return out


def dvb_text(raw):
    if not raw:
        return ""
    enc = "latin-1"
    if raw[0] < 0x20:
        first = raw[0]
        if first == 0x10:
            enc, raw = "iso8859-%d" % (raw[2] or 1), raw[3:]
        else:
            enc = {0x11: "utf-16-be", 0x15: "utf-8"}.get(first) or (
                "iso8859-%d" % (first + 4) if first <= 0x0B else "latin-1")
            raw = raw[1:]
    try:
        text = raw.decode(enc, "replace")
    except LookupError:
        text = raw.decode("latin-1")
    return "".join(c for c in text if c.isprintable()).strip()


def parse_pat(s):
    """{program number: PMT PID}"""
    return {s[i] << 8 | s[i + 1]: (s[i + 2] & 0x1F) << 8 | s[i + 3]
            for i in range(8, len(s) - 4, 4) if s[i] or s[i + 1]}


def parse_sdt(s):
    """{service_id: (name, type, scrambled)} from the SDT of the current multiplex."""
    out, i = {}, 11
    while i + 5 <= len(s) - 4:
        sid = s[i] << 8 | s[i + 1]
        scrambled = bool(s[i + 3] & 0x10)
        end = i + 5 + ((s[i + 3] & 0x0F) << 8 | s[i + 4])
        j = i + 5
        while j + 2 <= end:
            tag, n = s[j], s[j + 1]
            if tag == 0x48:
                d = s[j + 2:j + 2 + n]
                k = 2 + d[1]
                out[sid] = (dvb_text(d[k + 1:k + 1 + d[k]]), d[0], scrambled)
            j += 2 + n
        i = end
    return out


def parse_pmt(s):
    """Set of PIDs that make up the program (PCR, streams, ECM)."""
    pids = {(s[8] & 0x1F) << 8 | s[9]}

    def ca_pids(start, end):
        while start + 2 <= end:
            if s[start] == 0x09:
                pids.add((s[start + 4] & 0x1F) << 8 | s[start + 5])
            start += 2 + s[start + 1]

    i = 12 + ((s[10] & 0x0F) << 8 | s[11])
    ca_pids(12, i)
    while i + 5 <= len(s) - 4:
        pids.add((s[i + 1] & 0x1F) << 8 | s[i + 2])
        end = i + 5 + ((s[i + 3] & 0x0F) << 8 | s[i + 4])
        ca_pids(i + 5, end)
        i = end
    pids.discard(0x1FFF)
    return pids


def pmt_content(s):
    """(has audio, has video, audio/video PIDs) according to the PMT streams."""
    audio = video = False
    pids = set()
    i = 12 + ((s[10] & 0x0F) << 8 | s[11])
    while i + 5 <= len(s) - 4:
        stype = s[i]
        end = i + 5 + ((s[i + 3] & 0x0F) << 8 | s[i + 4])
        tags, j = set(), i + 5
        while j + 2 <= end:
            tags.add(s[j])
            j += 2 + s[j + 1]
        # MPEG audio, AAC ADTS/LATM; AC-3, E-AC-3, DTS, AAC in "private" streams
        if stype in (0x03, 0x04, 0x0F, 0x11) or stype == 0x06 and tags & {0x6A, 0x7A, 0x7B, 0x7C}:
            audio = True
            pids.add((s[i + 1] & 0x1F) << 8 | s[i + 2])
        elif stype in (0x01, 0x02, 0x10, 0x1B, 0x24):
            video = True
            pids.add((s[i + 1] & 0x1F) << 8 | s[i + 2])
        i = end
    return audio, video, frozenset(pids)


def build_pat(tsid, program, pmt_pid, counter):
    sec = bytes([0x00, 0xB0, 13, tsid >> 8, tsid & 0xFF, 0xC1, 0, 0,
                 program >> 8, program & 0xFF, 0xE0 | pmt_pid >> 8, pmt_pid & 0xFF])
    sec += crc32_mpeg(sec).to_bytes(4, "big")
    pkt = bytes([0x47, 0x40, 0x00, 0x10 | counter & 0x0F, 0x00]) + sec
    return pkt + b"\xff" * (188 - len(pkt))


class ProgramFilter:
    """Lets through a single program of the multiplex (and rewrites the PAT)."""

    def __init__(self, program):
        self.program = program
        self.pat, self.pmt = Sections(), Sections()
        self.pmt_pid, self.tsid, self.counter = None, 0, 0
        self.pids = {0x11, 0x12, 0x14}

    def filter(self, packets):
        out = []
        for p in packets:
            pid = pid_of(p)
            if pid == 0:
                for s in self.pat.feed(p):
                    if s[0] == 0:
                        self.tsid = s[3] << 8 | s[4]
                        self.pmt_pid = parse_pat(s).get(self.program, self.pmt_pid)
                if p[1] & 0x40 and self.pmt_pid is not None:
                    out.append(build_pat(self.tsid, self.program, self.pmt_pid, self.counter))
                    self.counter += 1
                continue
            if pid == self.pmt_pid:
                for s in self.pmt.feed(p):
                    if s[0] == 2 and (s[3] << 8 | s[4]) == self.program:
                        self.pids = {0x11, 0x12, 0x14} | parse_pmt(s)
                out.append(p)
            elif pid in self.pids:
                out.append(p)
        return out
