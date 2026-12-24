"""A small terminal emulator for bytediff.py: the screen and scrollback a byte stream leaves (one string per cell, its style and
link beside it). It knows what omc writes: cursor moves, erases, margins, the alternate screen, SGR, OSC 8. A resize keeps rows
unwrapped; a lower screen pushes rows into the scrollback from the top."""
import re, unicodedata

TOKEN = re.compile(rb"\x1b\[([\x30-\x3f]*)([\x20-\x2f]*)([\x40-\x7e])"            # CSI
                   rb"|\x1b\](.*?)(?:\x07|\x1b\\)"                              # OSC
                   rb"|\x1b[P_^X].*?\x1b\\"                                   # DCS, APC, PM, SOS
                   rb"|\x1b([\x20-\x2f]*[\x30-\x7e])|([\x00-\x1a\x1c-\x1f\x7f])|([^\x00-\x1f\x7f]+)", re.S)
PENDING = re.compile(rb"\x1b(?:\[[\x20-\x3f]*|\][^\x07]*|[P_^X].*|[\x20-\x2f]*)?\Z", re.S)
BLANK = (" ", "", "")


def width(ch):
    if unicodedata.combining(ch) or ch in "\u200d\ufe0f\ufe0e\u200b":
        return 0
    return 2 if unicodedata.east_asian_width(ch) in "WF" else 1


class Screen:
    def __init__(self, cols, rows):
        self.cols, self.rows = cols, rows
        self.lines = [[BLANK] * cols for _ in range(rows)]
        self.main = None  # the saved main screen while the alternate one shows
        self.scrollback = []
        self.row = self.col = 0
        self.style = self.link = ""
        self.top, self.bottom = 0, rows - 1
        self.wrap = self.shown = True
        self.saved = (0, 0)
        self.rest = b""

    def feed(self, data):
        data = self.rest + data
        self.rest = b""
        tail = PENDING.search(data, max(0, data.rfind(b"\x1b")))
        if tail:
            data, self.rest = data[:tail.start()], data[tail.start():]
        else:  # a character cut in the middle
            for n in (1, 2, 3):
                if len(data) >= n and data[-n] >= 0xC0:
                    if n < (2 if data[-n] < 0xE0 else 3 if data[-n] < 0xF0 else 4):
                        data, self.rest = data[:-n], data[-n:]
                    break
        for m in TOKEN.finditer(data):
            if m[7] is not None:
                self.text(m[7].decode("utf-8", "replace"))
            elif m[6] is not None:
                self.control(m[6])
            elif m[3] is not None:
                self.csi(m[1].decode(), m[2], m[3].decode())
            elif m[4] is not None:
                if m[4].startswith(b"8;"):
                    self.link = m[4].split(b";", 2)[2].decode("utf-8", "replace")
            elif m[5] is not None:
                self.escape(m[5])

    def resize(self, cols, rows):
        for lines in [self.lines] + ([self.main[0]] if self.main else []):
            for i, line in enumerate(lines):
                lines[i] = (line + [BLANK] * cols)[:cols]
            while len(lines) > rows:
                if lines is self.lines and self.row < rows and all(c == BLANK for c in lines[-1]):
                    lines.pop()
                    continue
                gone = lines.pop(0)
                if not self.main or lines is not self.lines:
                    self.scrollback.append(gone)
                if lines is self.lines:
                    self.row = max(0, self.row - 1)
            while len(lines) < rows:
                lines.append([BLANK] * cols)
        self.cols, self.rows = cols, rows
        self.top, self.bottom = 0, rows - 1
        self.row, self.col = min(self.row, rows - 1), min(self.col, cols - 1)

    def text(self, s):
        for ch in s:
            w = width(ch)
            if w == 0:
                if self.col > 0:
                    c = self.lines[self.row][self.col - 1]
                    self.lines[self.row][self.col - 1] = (c[0] + ch, c[1], c[2])
                continue
            if self.col + w > self.cols:
                if self.wrap:
                    self.col = 0
                    self.down()
                else:
                    self.col = self.cols - w
            line = self.lines[self.row]
            line[self.col] = (ch, self.style, self.link)
            if w == 2:
                line[self.col + 1] = ("", self.style, self.link)
            self.col += w

    def down(self):
        if self.row == self.bottom:
            self.scroll(1)
        elif self.row < self.rows - 1:
            self.row += 1

    def scroll(self, n):
        for _ in range(abs(n)):
            if n > 0:
                gone = self.lines.pop(self.top)
                if self.top == 0 and not self.main:
                    self.scrollback.append(gone)
                self.lines.insert(self.bottom, [BLANK] * self.cols)
            else:
                self.lines.pop(self.bottom)
                self.lines.insert(self.top, [BLANK] * self.cols)

    def control(self, c):
        if c == b"\n":
            self.down()
        elif c == b"\r":
            self.col = 0
        elif c == b"\b":
            self.col = max(0, self.col - 1)
        elif c == b"\t":
            self.col = min(self.cols - 1, self.col // 8 * 8 + 8)

    def escape(self, s):
        if s == b"7":
            self.saved = (self.row, self.col)
        elif s == b"8":
            self.row, self.col = self.saved
        elif s == b"D":
            self.down()
        elif s == b"M":
            if self.row == self.top:
                self.scroll(-1)
            else:
                self.row = max(0, self.row - 1)

    def csi(self, params, inter, final):
        if params[:1] in ("?", ">", "<", "="):
            if params[0] == "?" and final in "hl":
                for p in params[1:].split(";"):
                    self.mode(p, final == "h")
            return
        if inter:
            return
        if final == "m":
            self.sgr(params)
            return
        nums = [int(p) if p.isdigit() else 0 for p in params.split(";")]
        n = max(1, nums[0])
        blank = [BLANK if not self.background() else (" ", self.background(), "")]
        line = self.lines[self.row]
        if final == "A":
            self.row = max(self.top if self.row >= self.top else 0, self.row - n)
        elif final in "Be":
            self.row = min(self.bottom if self.row <= self.bottom else self.rows - 1, self.row + n)
        elif final in "Ca":
            self.col = min(self.cols - 1, self.col + n)
        elif final == "D":
            self.col = max(0, min(self.col, self.cols - 1) - n)
        elif final == "E":
            self.row, self.col = min(self.rows - 1, self.row + n), 0
        elif final == "F":
            self.row, self.col = max(0, self.row - n), 0
        elif final in "G`":
            self.col = min(self.cols, n) - 1
        elif final == "d":
            self.row = min(self.rows, n) - 1
        elif final in "Hf":
            self.row = min(self.rows, n) - 1
            self.col = min(self.cols, max(1, nums[1] if len(nums) > 1 else 1)) - 1
        elif final == "K":
            at = min(self.col, self.cols - 1)
            a, b = {0: (at, self.cols), 1: (0, at + 1)}.get(nums[0], (0, self.cols))
            line[a:b] = blank * (b - a)
        elif final == "J":
            if nums[0] == 3:
                self.scrollback.clear()
                return
            at = min(self.col, self.cols - 1)
            if nums[0] == 0:
                line[at:] = blank * (self.cols - at)
            elif nums[0] == 1:
                line[:at + 1] = blank * (at + 1)
            for r in {0: range(self.row + 1, self.rows), 1: range(0, self.row)}.get(nums[0], range(self.rows)):
                self.lines[r] = blank * self.cols
        elif final in "LM":
            for _ in range(min(n, self.bottom - self.row + 1)):
                self.lines.pop(self.bottom if final == "L" else self.row)
                self.lines.insert(self.row if final == "L" else self.bottom, blank * self.cols)
        elif final == "P":
            self.lines[self.row] = (line[:self.col] + line[self.col + n:] + blank * n)[:self.cols]
        elif final == "@":
            self.lines[self.row] = (line[:self.col] + blank * n + line[self.col:])[:self.cols]
        elif final == "X":
            b = min(self.cols, self.col + n)
            line[self.col:b] = blank * (b - self.col)
        elif final == "S":
            self.scroll(n)
        elif final == "T":
            self.scroll(-n)
        elif final == "r":
            self.top = n - 1
            self.bottom = min(self.rows, nums[1] if len(nums) > 1 and nums[1] else self.rows) - 1
            self.row = self.col = 0

    def mode(self, p, on):
        if p == "7":
            self.wrap = on
        elif p == "25":
            self.shown = on
        elif p in ("1049", "1047", "47") and on != bool(self.main):
            if on:
                self.main = (self.lines, self.row, self.col)
                self.lines = [[BLANK] * self.cols for _ in range(self.rows)]
            else:
                self.lines, self.row, self.col = self.main
                self.row, self.col = min(self.row, self.rows - 1), min(self.col, self.cols - 1)
                self.main = None

    # SGR: attributes as a canonical string, so equal looks written differently compare equal
    def sgr(self, params):
        attrs = dict(a.split("=", 1) for a in self.style.split(" ") if a)
        ps = params.replace(":", ";").split(";") if params else ["0"]
        i = 0
        while i < len(ps):
            p = int(ps[i] or 0)
            if p == 0:
                attrs.clear()
            elif p in (38, 48, 58):
                size = 5 if ps[i + 1:i + 2] == ["2"] else 3
                attrs[{38: "fg", 48: "bg", 58: "ul"}[p]] = ";".join(ps[i + 1:i + size])
                i += size - 1
            elif 30 <= p <= 37 or 90 <= p <= 97:
                attrs["fg"] = str(p)
            elif 40 <= p <= 47 or 100 <= p <= 107:
                attrs["bg"] = str(p)
            elif p in (39, 49, 59):
                attrs.pop({39: "fg", 49: "bg", 59: "ul"}[p], None)
            elif p in (22, 23, 24, 25, 27, 28, 29):
                for on in {22: (1, 2), 24: (4, 21), 25: (5, 6)}.get(p, (p - 20,)):
                    attrs.pop(str(on), None)
            else:
                attrs[str(p)] = "1"
            i += 1
        self.style = " ".join("%s=%s" % kv for kv in sorted(attrs.items()))

    def background(self):
        return " ".join(a for a in self.style.split(" ") if a.startswith("bg="))

    def state(self):
        """what a user sees and can scroll back to"""
        return ([tuple(line) for line in self.scrollback], [tuple(line) for line in self.lines],
                (self.row, min(self.col, self.cols - 1), self.shown), bool(self.main))


def plain(line):
    return "".join(c[0] for c in line).rstrip()
