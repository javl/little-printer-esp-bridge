"""
Read the current network key from an EZSP dongle (bellows).
Usage: python3 dump_nwk_key.py [/dev/ttyUSB0]
Stop any running bridge process before running this.
"""
import asyncio
import sys

import bellows.types as t
from bellows.ezsp import EZSP

PORT = sys.argv[1] if len(sys.argv) > 1 else "/dev/ttyUSB0"


async def main():
    print(f"Connecting to {PORT} ...")
    ezsp = EZSP({"path": PORT, "baudrate": 115200, "flow_control": None})
    await ezsp.connect()

    # Read current network key
    (status, key_struct) = await ezsp.getKey(t.EmberKeyType.CURRENT_NETWORK_KEY)
    print(f"getKey status: {status}")
    print(f"key struct: {key_struct}")

    if hasattr(key_struct, 'key'):
        key_bytes = bytes(key_struct.key)
        print(f"\nNetwork key (hex): {key_bytes.hex()}")
        print(f"Sequence number:   {key_struct.sequenceNumber}")
    else:
        print(f"Raw: {key_struct}")

    # Also dump trust center link key
    try:
        (status2, tc_key) = await ezsp.getKey(t.EmberKeyType.TRUST_CENTER_LINK_KEY)
        print(f"\nTC link key status: {status2}")
        if hasattr(tc_key, 'key'):
            print(f"TC link key (hex): {bytes(tc_key.key).hex()}")
    except Exception as e:
        print(f"TC key read failed: {e}")

    await ezsp.disconnect()


asyncio.run(main())
