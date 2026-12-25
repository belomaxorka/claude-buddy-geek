#!/usr/bin/env python3
"""Drive a BUDDY_TEST build over USB: inject snapshots, press the button,
check the decisions and save screenshots.

    python tools/device_test.py COM5 out_dir
"""
import json, os, struct, sys, time, zlib
import serial

port, out = sys.argv[1], sys.argv[2]
os.makedirs(out, exist_ok=True)
s = serial.Serial()
s.port, s.baudrate, s.timeout = port, 115200, 0.2
s.dtr, s.rts = True, False
s.open()
if hasattr(s, "set_buffer_size"):
    s.set_buffer_size(rx_size=1 << 19)     # Windows default drops screenshots
log, fails = [], []


def send(obj):
    s.write((json.dumps(obj, ensure_ascii=False) + "\n").encode())
    s.flush()


def pump(sec):
    end, got = time.time() + sec, []
    while time.time() < end:
        l = s.readline().decode("utf8", "replace").strip()
        if l:
            got.append(l)
            log.append(l)
    return got


def state():
    send({"cmd": "state"})
    for l in pump(0.5)[::-1]:
        if l.startswith("TEST-STATE"):
            return dict(kv.split("=", 1) for kv in l.split()[1:] if "=" in kv)
    return {}


def grab():
    pump(0.2)
    send({"cmd": "shot"})
    rows, head, end = [], None, time.time() + 5
    while time.time() < end:
        l = s.readline().decode("ascii", "replace").strip()
        if l.startswith("TEST-SHOT"):
            head = list(map(int, l.split()[1:]))
        elif l == "TEST-END":
            break
        elif head and len(l) == 540:
            rows.append(bytes.fromhex(l))
    return head, rows


def shot(name):
    for _ in range(4):
        head, rows = grab()
        if head and len(rows) == head[1]:
            break
    else:
        check("screenshot " + name, False, "%s rows" % len(rows))
        return
    w, h, rot = head
    px = struct.unpack("<%dH" % (w * h), b"".join(rows))
    rgb = [((c >> 11) * 255 // 31, (c >> 5 & 63) * 255 // 63, (c & 31) * 255 // 31) for c in px]
    img = [rgb[y * w:(y + 1) * w] for y in range(h)]
    for _ in range(rot):                       # undo the panel rotation
        img = [list(r) for r in zip(*img)][::-1]
    img = [[c for c in r for _ in range(3)] for r in img for _ in range(3)]
    raw = b"".join(b"\0" + bytes(v for c in r for v in c) for r in img)
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    with open(os.path.join(out, name + ".png"), "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", len(img[0]), len(img), 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


def press(ms, wait=0.4):
    send({"cmd": "btn", "ms": ms})
    return pump(ms / 1000 + wait)


def decisions(lines):
    return [json.loads(l.split(" ", 1)[1]) for l in lines if l.startswith("TEST-DECISION")]


def check(name, ok, info=""):
    print(("PASS " if ok else "FAIL ") + name, info)
    if not ok:
        fails.append(name)


def snap(**kw):
    base = {"total": 3, "running": 1, "waiting": 0, "msg": "working", "tokens": 1000, "tokens_today": 31200,
            "entries": ["10:42 git push", "10:41 Исправляю экран и кнопку", "10:39 reading file src/app.cpp"]}
    base.update(kw)
    send(base)


def ask(pid, hint="git push origin main", tool="Bash"):
    snap(waiting=1, msg="approve: " + tool, prompt={"id": pid, "tool": tool, "hint": hint})


pump(1.0)
send({"cmd": "usb_only"})                   # keep the real Claude app out of the test
st = state()
check("device answers", bool(st), st)
shot("01_not_connected")
send({"time": [1798225200, 10800]})
snap(running=0, msg="idle")
pump(0.5); shot("02_idle_clock")
snap(); pump(0.5); shot("03_working")

ask("req_1"); pump(0.8); shot("04_prompt")
d = decisions(press(120))
check("tap allows once", d == [{"cmd": "permission", "id": "req_1", "decision": "once"}], d)
d = decisions(press(120))
check("second tap sends nothing", d == [], d)

ask("req_2"); pump(0.8)
d = decisions(press(1100))
check("hold denies", d == [{"cmd": "permission", "id": "req_2", "decision": "deny"}], d)

ask("req_3"); d = decisions(press(120, 0.2))
check("press right after a prompt appears is ignored", d == [], d)
snap(); pump(0.5)
send({"cmd": "btn", "ms": 500}); pump(0.15); ask("req_4"); d = decisions(pump(1.2))
check("press begun before the prompt is ignored", d == [], d)
pump(0.3); ask("req_4"); pump(0.3)
send({"cmd": "btn", "ms": 400}); pump(0.1); ask("req_5", "rm -rf build"); d = decisions(pump(1.2))
check("prompt swapped mid-press is ignored", d == [], d)
send({"evt": "turn", "role": "assistant", "content": []}); pump(0.3)
check("turn event keeps the prompt", state().get("prompt") == "req_5")

ask("req_6", "powershell -Command \"Get-ChildItem -Recurse C:\\Проекты | Remove-Item -Force\" && echo готово; " + "x" * 420)
pump(0.6); shot("05_prompt_long")
ask("req_7", "Изменить файл настроек проекта", "mcp__my_server__update_settings"); pump(0.6); shot("06_prompt_ru")
snap(); pump(0.4)
snap(waiting=1, msg="1 running"); pump(0.6); shot("07_waiting_on_pc")
d = decisions(press(120) + press(900))
check("no decision without a prompt", d == [], d)
check("hold opens the menu from there", state().get("menu") == "1")
for _ in range(8): press(80, 0.2)
press(750)
snap(); pump(0.3)
while state().get("page") != "0": press(100)
for i, n in enumerate(["stats", "claude", "device", "help"]):
    press(100); shot("1%d_%s" % (i, n))
press(100)
check("pages wrap to home", state().get("page") == "0")
press(750); check("hold opens menu", state().get("menu") == "1"); shot("20_menu")
for _ in range(8): press(80, 0.2)
check("menu reaches close", state().get("sel") == "8", state())
press(750); check("close shuts menu", state().get("menu") == "0")
send({"cmd": "set_rot", "rot": 0}); snap(); pump(0.4); shot("30_portrait_home")
ask("req_8", "npm run build && npm test"); pump(0.6); shot("31_portrait_prompt")
snap(); pump(0.3)
press(750); shot("32_portrait_menu"); press(80)
send({"cmd": "set_rot", "rot": 1})
st = state(); check("heap healthy", int(st.get("min", 0)) > 40000, st)
check("no reboot during test", not any("rst:0x" in l for l in log[5:]))
print("\n".join(l for l in log if l.startswith("[")))
print("FAILED: " + ", ".join(fails) if fails else "ALL PASSED")
sys.exit(bool(fails))
