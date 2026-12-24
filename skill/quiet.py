"""Keeps hidden windows silent, and hides late windows of apps that were started hidden. Started by `headless`, ends by itself when no window is hidden.

Uses each stream's softMute, which nothing remembers. Do not mute or move streams instead: WirePlumber and Arctis Sound
Manager save that under the app's name, and the owner's own windows of the same app go silent later on.
"""
import json, os, queue, signal, socket, subprocess, sys, threading, time
from pathlib import Path

HIDDEN = "special:headless"
READY = Path(os.environ["XDG_RUNTIME_DIR"]) / "headless" / "quiet.ready"
DOUBT = 1.5  # seconds a new stream of a shared app stays silent while we find out which window it belongs to


def clients():
    with socket.socket(socket.AF_UNIX) as s:
        s.connect(f'{os.environ["XDG_RUNTIME_DIR"]}/hypr/{os.environ["HYPRLAND_INSTANCE_SIGNATURE"]}/.socket.sock')
        s.sendall(b"j/clients")
        data = b""
        while part := s.recv(65536):
            data += part
    return [w for w in json.loads(data) if w["mapped"]]


def dispatch(lua): subprocess.run(["hyprctl", "dispatch", lua], capture_output=True)


def started_hidden(pid):
    try:
        young = time.time() - os.stat(f"/proc/{pid}").st_ctime < 30
        return young and b"HEADLESS=1" in Path(f"/proc/{pid}/environ").read_bytes().split(b"\0")
    except OSError:
        return False


class Quiet:
    def __init__(self):
        self.obj, self.born, self.silent, self.titles, self.sent = {}, {}, {}, {}, {}
        self.start = time.time()
        self.known, self.shown = {w["stableId"] for w in clients()}, set()
        self.cli = subprocess.Popen(["pw-cli"], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True)

    def update(self, items):
        for o in items:
            if o.get("info") is None and "type" not in o:
                self.obj.pop(o["id"], None)
                self.born.pop(o["id"], None)
                self.silent.pop(o["id"], None)
                self.sent.pop(o["id"], None)
            else:
                self.obj.setdefault(o["id"], {}).update(o)

    def mute(self, i, on, again=False):
        """softMute set before a stream starts, or before the app sets its volume, is dropped while still being reported
        as true. So never trust the reported value: send it again on every change of the stream, and on a timer."""
        info = self.obj[i]["info"]
        props = {k: v for k, v in (info.get("params", {}).get("Props") or [{}])[0].items() if k != "softMute"}
        now = (on, info.get("state"), json.dumps(props, sort_keys=True), json.dumps(info.get("params", {}).get("Format")))
        if again or self.sent.get(i) != now:
            self.sent[i] = now
            self.cli.stdin.write(f"set-param {i} Props {{ softMute: {str(on).lower()} }}\n")
            self.cli.stdin.flush()

    def owner(self, pid, pids):
        while pid > 1:
            if pid in pids:
                return pid
            try:
                pid = int(Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[1])
            except OSError:
                return None

    def step(self, again):
        """Returns True while some window is hidden."""
        ws = clients()
        out = {w["pid"] for w in ws if w["workspace"]["name"] != HIDDEN and w["stableId"] in self.known}
        own = {w["pid"] for w in ws if w["workspace"]["name"] == HIDDEN} - out  # every window it had is hidden
        for w in ws:
            if w["stableId"] not in self.known and w["workspace"]["name"] != HIDDEN and w["pid"] not in self.shown \
                    and (started_hidden(w["pid"]) or w["pid"] in own):  # an app that restarted itself, or a late dialog
                where = f'window = "address:{w["address"]}"'
                dispatch(f'hl.dsp.window.move({{ workspace = "{HIDDEN}", follow = false, {where} }})')
                dispatch(f'hl.dsp.window.set_prop({{ prop = "render_unfocused", value = "1", {where} }})')
                w["workspace"]["name"] = HIDDEN
            elif w["workspace"]["name"] != HIDDEN:
                self.shown.add(w["pid"])  # handed to the owner: from now on its windows are theirs
            self.known.add(w["stableId"])
        hid = [w for w in ws if w["workspace"]["name"] == HIDDEN]
        seen = [w for w in ws if w["workspace"]["name"] != HIDDEN]
        for w in hid:
            self.titles.setdefault(w["pid"], set()).add(w["title"])
        now = time.time()
        for n in [o for o in self.obj.values() if o.get("type") == "PipeWire:Interface:Node" and o.get("info")]:
            p, i = n["info"].get("props") or {}, n["id"]
            if p.get("media.class") != "Stream/Output/Audio" or not p.get("application.process.id"):
                continue
            pid = self.owner(int(p["application.process.id"]), {w["pid"] for w in ws})
            born = self.born.setdefault(i, 0 if now - self.start < 1 else now)
            name = p.get("media.name") or ""
            has = lambda titles: len(name) > 2 and any(t.startswith(name) for t in titles)
            theirs = has(w["title"] for w in seen if w["pid"] == pid)
            if pid not in {w["pid"] for w in hid}:
                quiet = False
            elif pid not in {w["pid"] for w in seen}:
                quiet = True
            elif has(w["title"] for w in hid if w["pid"] == pid):
                quiet = i in self.silent or not theirs or born > 0
            elif theirs:
                quiet = False
            elif has(self.titles.get(pid, ())):  # another tab of a hidden window
                quiet = True
            else:
                quiet = now - born < DOUBT or self.silent.get(i, False)
                if quiet:
                    self.silent.setdefault(i, False)
                    self.mute(i, True, again)
                    continue
            if quiet:
                self.silent[i] = True  # sure
                self.mute(i, True, again)
            elif i in self.silent:
                del self.silent[i]
                self.mute(i, False)
        return bool(hid)


def main():
    q, dec = queue.Queue(), json.JSONDecoder()
    dump = subprocess.Popen(["pw-dump", "-m", "-N"], stdout=subprocess.PIPE)

    def read():
        buf = ""
        while part := os.read(dump.stdout.fileno(), 1 << 20):
            buf += part.decode(errors="replace")
            while buf := buf.lstrip():
                try:
                    items, end = dec.raw_decode(buf)
                except json.JSONDecodeError:
                    break
                buf = buf[end:]
                q.put(items)
        q.put(None)
    threading.Thread(target=read, daemon=True).start()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit())
    me, last, told = Quiet(), time.time() + 40, 0  # time for the first window to open
    try:
        while time.time() < last:
            try:
                young = [i for i in me.silent if time.time() - me.born[i] < 1]
                batch = [q.get(timeout=0.004 if young else 0.25)]
                while not q.empty():
                    batch.append(q.get())
            except queue.Empty:
                batch = []
                if young:  # the moment it really starts is not announced in time, so keep saying it
                    for i in young:
                        me.mute(i, True, again=True)
                    if time.time() - told < 0.1:
                        continue
            for items in batch:
                if items is None:
                    sys.exit("pw-dump ended")
                me.update(items)
            hidden = me.step(time.time() - told > 0.2)
            if time.time() - told > 0.2:
                told = time.time()
            if me.obj:
                READY.touch()
            if hidden:
                last = time.time() + 4
    finally:
        READY.unlink(missing_ok=True)
        for i in list(me.silent):
            me.mute(i, False)
        me.cli.stdin.write("quit\n")
        me.cli.stdin.close()
        time.sleep(0.5)
        me.cli.kill()
        dump.kill()


main()
