import asyncio
from bleak import BleakClient, BleakScanner

CMD_CHR  = "01FF0000-CC00-1000-8000-00805f9b34fb"
STAT_CHR = "02FF0000-CC00-1000-8000-00805f9b34fb"

def on_notify(_h, data: bytearray):
    print(f"notify: state={data[0]} volume={data[1]}")

async def main():
    print("scanning...")
    devs = await BleakScanner.discover(timeout=5.0)
    dev = next((d for d in devs if d.name == "ESP32-P4-mediacenter"), None)
    if not dev:
        print("not found")
        return
    print("found:", dev.name, dev.address)
    async with BleakClient(dev) as client:
        await client.start_notify(STAT_CHR, on_notify)
        for label, data in [("play", b"\x01"), ("pause", b"\x02"),
                            ("toggle", b"\x03"),
                            ("next", b"\x04"), ("prev", b"\x05"),
                            ("volume=42", b"\x10\x42")]:
            await client.write_gatt_char(CMD_CHR, data)
            await asyncio.sleep(1)
        await client.stop_notify(STAT_CHR)

asyncio.run(main())
