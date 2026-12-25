#!/usr/bin/env python3
"""End-to-end Bluetooth check of a BUDDY_TEST build from Windows.

    python tools/ble_check.py COM5

Verifies that an unpaired client gets nothing, pairs with the passkey, answers
a prompt with the (virtual) button, reconnects, then removes the test pairing.
Close the Hardware Buddy connection in the Claude app first.
"""
import asyncio, json, queue, sys, threading, time
import serial
from bleak import BleakClient, BleakScanner
from winrt.windows.devices.bluetooth import BluetoothLEDevice
from winrt.windows.devices.enumeration import DevicePairingKinds, DevicePairingProtectionLevel

BASE = "6e40000%d-b5a3-f393-e0a9-e50e24dcca9e"
RX, TX = BASE % 2, BASE % 3
ser = serial.Serial()
ser.port, ser.baudrate, ser.timeout = sys.argv[1], 115200, 0.1
ser.dtr, ser.rts = True, False
ser.open()
codes, fails = queue.Queue(), []


def reader():
    while True:
        l = ser.readline().decode("utf8", "replace").strip()
        if l.startswith("TEST-PASSKEY"):
            codes.put(l.split()[1])
        elif l:
            print("   board:", l)


threading.Thread(target=reader, daemon=True).start()


def check(name, ok, info=""):
    print(("PASS " if ok else "FAIL ") + name, info)
    if not ok:
        fails.append(name)


def valid_status(d):
    """Same rules as the desktop app; one miss and it shows "No response"."""
    num = lambda o, *ks: all(type(o.get(k)) in (int, float) for k in ks)
    return bool(d) and isinstance(d.get("name"), str) \
        and num(d.get("bat", {}), "pct", "mV", "mA") and isinstance(d["bat"].get("usb"), bool) \
        and num(d.get("sys", {}), "up", "heap") \
        and num(d.get("stats", {}), "appr", "deny", "vel", "nap", "lvl")


async def talk(dev, tag):
    buf = bytearray()
    async with BleakClient(dev, timeout=20) as c:
        await c.start_notify(TX, lambda _, b: buf.extend(b))
        async def send(o, resp=False):
            data = (json.dumps(o, ensure_ascii=False) + "\n").encode()
            for i in range(0, len(data), 180):
                await c.write_gatt_char(RX, data[i:i + 180], response=resp)
        await send({"cmd": "status"})
        await asyncio.sleep(1.5)
        lines = [json.loads(l) for l in bytes(buf).decode().splitlines() if l]
        ack = next((l for l in lines if l.get("ack") == "status"), {})
        check(tag + ": status answered, link secure", ack.get("data", {}).get("sec") is True, ack)
        check(tag + ": status has every field the Claude app requires", valid_status(ack.get("data")))
        for hold, want in ((120, "once"), (1100, "deny")):
            buf.clear()
            pid = "ble_%s_%d" % (tag, hold)
            await send({"total": 1, "running": 0, "waiting": 1, "msg": "approve", "entries": ["10:41 Длинная строка на русском языке " * 2] * 8,
                        "prompt": {"id": pid, "tool": "Bash", "hint": "git push"}})
            await asyncio.sleep(0.9)
            ser.write(b'{"cmd":"btn","ms":%d}\n' % hold)
            await asyncio.sleep(hold / 1000 + 0.8)
            got = [json.loads(l) for l in bytes(buf).decode().splitlines() if l]
            check("%s: %s reaches the PC" % (tag, want), got == [{"cmd": "permission", "id": pid, "decision": want}], got)


async def find():
    return await BleakScanner.find_device_by_filter(lambda d, a: (a.local_name or "").startswith("Claude"), timeout=15)


async def win(dev):
    return await BluetoothLEDevice.from_bluetooth_address_async(int(dev.address.replace(":", ""), 16))


async def pair(dev, tag):
    async with BleakClient(dev, timeout=20) as c:
        try:
            await c.start_notify(TX, lambda *_: None)
            check(tag + ": unpaired subscribe is refused", False)
        except Exception as e:
            check(tag + ": unpaired subscribe is refused", "Authentication" in str(e), e)
    pairing = (await win(dev)).device_information.pairing
    if pairing.is_paired:
        sys.exit("already paired, stopping so a real pairing is not removed")

    def on_request(_, args):
        d = args.get_deferral()
        try:
            args.accept_with_pin(codes.get(timeout=20))
        finally:
            d.complete()

    token = pairing.custom.add_pairing_requested(on_request)
    r = await pairing.custom.pair_with_protection_level_async(
        DevicePairingKinds.PROVIDE_PIN, DevicePairingProtectionLevel.ENCRYPTION_AND_AUTHENTICATION)
    pairing.custom.remove_pairing_requested(token)
    check(tag + ": pairing with the passkey", r.status in (0, 3), r.status)
    if r.status in (0, 3):
        gone = asyncio.Event()
        async with BleakClient(dev, timeout=20, disconnected_callback=lambda _: gone.set()) as c:
            await c.write_gatt_char(RX, b'{"cmd":"status"}\n', response=True)
            try:
                await asyncio.wait_for(gone.wait(), 8)
            except asyncio.TimeoutError:
                pass
        check(tag + ": link is renewed once after pairing", gone.is_set())
        await asyncio.sleep(2)
    return r.status in (0, 3)


async def main():
    paired = []
    try:
        dev = await find()
        check("board is advertising", dev is not None)
        if not dev or not await pair(dev, "first"):
            return
        paired.append(dev)
        await talk(dev, "first")
        await asyncio.sleep(2)
        await talk(dev, "reconnect")
        # The stick loses its keys while Windows keeps its own.
        async with BleakClient(dev, timeout=20) as c:
            await c.write_gatt_char(RX, b'{"cmd":"unpair"}\n', response=True)
            await asyncio.sleep(0.5)
        await asyncio.sleep(3)
        again = await find()
        check("lost keys: stick returns as a new device", again is not None and again.address != dev.address,
              again and (dev.name, again.name))
        if again and await pair(again, "lost keys"):
            paired.append(again)
            await talk(again, "lost keys")
    finally:
        for d in paired:
            u = await (await win(d)).device_information.pairing.unpair_async()
            print("test pairing removed:", u.status)


asyncio.run(main())
print("FAILED: " + ", ".join(fails) if fails else "ALL PASSED")
sys.exit(bool(fails))
