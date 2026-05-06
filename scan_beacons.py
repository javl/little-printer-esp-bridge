"""
Active-scan all Zigbee channels via Sonoff dongle and print any beacons found.
Usage: python3 scan_beacons.py [/dev/ttyUSB0]
"""
import asyncio
import sys

import bellows.types as t
from bellows.ezsp import EZSP

PORT = sys.argv[1] if len(sys.argv) > 1 else "/dev/ttyUSB0"
# All 802.15.4 channels 11-26
CHANNEL_MASK = 0x07FFF800
SCAN_DURATION = 5  # exponent; ≈ (2^5 + 1) * 15.36 ms per channel ≈ 8 s total
ok_beacons = 0

async def main():
    global ok_beacons
    print(f"Connecting to {PORT} ...")
    ezsp = EZSP({"path": PORT, "baudrate": 115200, "flow_control": None})
    await ezsp.connect()

    ver = await ezsp.version()
    print(f"EZSP version: {ver}")

    beacons = []
    scan_done = asyncio.Event()

    def on_frame(frame_name, *args):
        global ok_beacons
        if frame_name == "networkFoundHandler":
            beacons.append(args)
            raw = args[0]
            if isinstance(raw, list) and len(raw) >= 3:
                nwk, lqi, rssi = raw[0], raw[1], raw[2]
                if nwk.allowingJoin:
                    ok_beacons += 1
                    epan_bytes = bytes(nwk.extendedPanId) if hasattr(nwk, 'extendedPanId') else b''
                    epan_hex = epan_bytes[::-1].hex()  # reverse to little-endian string
                    print(f"  BEACON  ch={nwk.channel:2d}  PAN=0x{nwk.panId:04x}"
                          f"  EPAN={epan_hex}"
                          f"  join={nwk.allowingJoin}  stackProfile={nwk.stackProfile}"
                          f"  LQI={lqi}  RSSI={rssi:+d} dBm")
            else:
                print(f"  BEACON raw: {args}")
        elif frame_name == "scanCompleteHandler":
            raw = args[0] if args else []
            status = raw[1] if isinstance(raw, list) and len(raw) > 1 else raw
            print(f"Scan complete: {status}")
            scan_done.set()

    ezsp.add_callback(on_frame)

    print(f"Starting active scan on all channels (mask=0x{CHANNEL_MASK:08x}) ...")
    try:
        result = await ezsp.startScan(
            scanType=t.EzspNetworkScanType.ACTIVE_SCAN,
            channelMask=CHANNEL_MASK,
            duration=SCAN_DURATION,
        )
        print(f"startScan → {result}")
    except Exception as e:
        # MAC_COMMAND_TRANSMIT_FAILURE on own channel is normal when NCP has a live network.
        # Beacons from other channels still arrive via callbacks.
        print(f"startScan exception (expected on own channel): {e}")

    try:
        await asyncio.wait_for(scan_done.wait(), timeout=30.0)
    except asyncio.TimeoutError:
        print("Scan timed out")

    await ezsp.disconnect()

    print(f"\n=== Found {ok_beacons} beacon(s) ===")


asyncio.run(main())
