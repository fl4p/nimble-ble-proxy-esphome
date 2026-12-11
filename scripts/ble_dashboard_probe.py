#!/usr/bin/env python3
"""
nimble-ble-proxy dashboard probe over Web Bluetooth's GATT protocol.

Same wire format as web/index.html:
  - REQUEST  char  (write):   "<METHOD> <PATH>?<query>" framed as
                              [u8 flags][u8 reqId][payload], flags bit0=FIN.
  - RESPONSE char (notify):   fragments [u8 flags][u8 reqId][payload],
                              reassembled on FIN. bit1=ERR turns the body
                              into an exception message.

REQUEST and RESPONSE need a paired link (LE Secure Connections passkey
entry; the device's 6-digit passkey is shown by GET /dashauth over WiFi).
Pairing is one-time per computer; the bond is kept on both sides.

  Linux/BlueZ: --passkey N registers a D-Bus pairing agent (KeyboardOnly)
               for this run, pairs (org.bluez.Device1.Pair) unless already
               paired, and answers BlueZ's passkey request with N.
               Needs dbus-fast (installed with bleak on Linux) and access to
               the system bus (root, or a user in the "bluetooth" group).
               --unpair removes the BlueZ bond first (to test pairing again).
  macOS:       the first protected request makes macOS show a pairing
               dialog; type the passkey there. --passkey/--unpair are
               ignored (forget the device in System Settings > Bluetooth).

Run:
  pip install bleak
  python3 scripts/ble_dashboard_probe.py           # canned probe set
  python3 scripts/ble_dashboard_probe.py /stats.json /clone   # specific calls
  python3 scripts/ble_dashboard_probe.py --watch /stats.json  # poll forever
  python3 scripts/ble_dashboard_probe.py --adapter hci0 --passkey 123456 /nat
"""

from __future__ import annotations

import argparse
import asyncio
import sys
import time
from typing import Optional

from bleak import BleakClient, BleakScanner

AGENT_PATH = "/org/nbp/dashboard_probe_agent"

SVC  = "6e627062-7072-7879-0001-000000000000"
REQ  = "6e627062-7072-7879-0001-000000000001"
RESP = "6e627062-7072-7879-0001-000000000002"

FRAME_FIN = 0x01
FRAME_ERR = 0x02


class Dashboard:
    def __init__(self, client: BleakClient):
        self.client = client
        self._next_id = 0
        self._pending: dict[int, asyncio.Future] = {}
        self._chunks: dict[int, list[bytes]] = {}

    def _on_notify(self, _char, data: bytearray) -> None:
        if len(data) < 2:
            return
        flags = data[0]
        rid = data[1]
        self._chunks.setdefault(rid, []).append(bytes(data[2:]))
        if flags & FRAME_FIN:
            payload = b"".join(self._chunks.pop(rid, []))
            fut = self._pending.pop(rid, None)
            if fut and not fut.done():
                if flags & FRAME_ERR:
                    fut.set_exception(RuntimeError(
                        payload.decode("utf-8", errors="replace")))
                else:
                    fut.set_result(payload)

    async def start(self) -> None:
        await self.client.start_notify(RESP, self._on_notify)

    async def call(self, line: str, timeout: float = 8.0) -> bytes:
        self._next_id = (self._next_id + 1) & 0xFF
        rid = self._next_id
        frame = bytes([FRAME_FIN, rid]) + line.encode("utf-8")
        fut: asyncio.Future = asyncio.get_event_loop().create_future()
        self._pending[rid] = fut
        await self.client.write_gatt_char(REQ, frame, response=True)
        try:
            return await asyncio.wait_for(fut, timeout)
        except asyncio.TimeoutError:
            self._pending.pop(rid, None)
            self._chunks.pop(rid, None)
            raise


def fmt_preview(body: bytes, n: int = 120) -> str:
    # Strip a trailing NUL terminator that snprintf may have left behind.
    body = body.rstrip(b"\x00")
    s = body[:n].decode("utf-8", errors="replace")
    if len(body) > n:
        s += "…"
    return s


async def find_device(name_hint: Optional[str], scan_seconds: float,
                      adapter: Optional[str] = None,
                      address: Optional[str] = None):
    kw = {"adapter": adapter} if adapter else {}
    if address:
        print(f"scanning for {address}… (timeout {scan_seconds}s)")
        d = await BleakScanner.find_device_by_address(
            address, timeout=scan_seconds, **kw)
        if d is None:
            print("  not found", file=sys.stderr)
        return d
    print(f"scanning for service {SVC[:8]}… (timeout {scan_seconds}s)")
    devices = await BleakScanner.discover(
        timeout=scan_seconds, service_uuids=[SVC], **kw)
    if not devices:
        print("  no devices found", file=sys.stderr)
        return None
    for d in devices:
        print(f"  {d.address}  name={d.name!r}")
    if name_hint:
        for d in devices:
            if d.name and name_hint.lower() in d.name.lower():
                return d
        print(f"no match for {name_hint!r}; picking first", file=sys.stderr)
    return devices[0]


def _bluez_dev_path(adapter: Optional[str], address: str) -> str:
    return (f"/org/bluez/{adapter or 'hci0'}/dev_"
            + address.upper().replace(":", "_"))


async def bluez_pair(adapter: Optional[str], address: str,
                     passkey: Optional[int], unpair: bool) -> None:
    """Pair with BlueZ through our own Agent1 (Linux only).

    BlueZ hands a Pair() call's passkey request to the agent registered by
    the D-Bus connection that called Pair(), so the agent and the call share
    one connection and no default agent is needed.
    """
    from dbus_fast import BusType
    from dbus_fast.aio import MessageBus
    from dbus_fast.errors import DBusError
    from dbus_fast.service import ServiceInterface, method

    class Agent(ServiceInterface):
        def __init__(self):
            super().__init__("org.bluez.Agent1")

        @method()
        def Release(self):
            pass

        @method()
        def RequestPinCode(self, device: "o") -> "s":
            raise DBusError("org.bluez.Error.Rejected", "no PIN code")

        @method()
        def DisplayPinCode(self, device: "o", pincode: "s"):
            pass

        @method()
        def RequestPasskey(self, device: "o") -> "u":
            print(f"  agent: BlueZ asks for the passkey of {device}, "
                  f"answering {passkey:06d}")
            return passkey

        @method()
        def DisplayPasskey(self, device: "o", passkey_: "u", entered: "q"):
            pass

        @method()
        def RequestConfirmation(self, device: "o", passkey_: "u"):
            # Numeric comparison would mean the device is not the proxy
            # dashboard (it only does passkey entry).
            raise DBusError("org.bluez.Error.Rejected",
                            "numeric comparison not expected")

        @method()
        def RequestAuthorization(self, device: "o"):
            raise DBusError("org.bluez.Error.Rejected", "not expected")

        @method()
        def AuthorizeService(self, device: "o", uuid: "s"):
            pass

        @method()
        def Cancel(self):
            print("  agent: BlueZ cancelled the pairing")

    bus = await MessageBus(bus_type=BusType.SYSTEM).connect()
    try:
        path = _bluez_dev_path(adapter, address)
        if unpair:
            adp = f"/org/bluez/{adapter or 'hci0'}"
            obj = bus.get_proxy_object(
                "org.bluez", adp, await bus.introspect("org.bluez", adp))
            try:
                await obj.get_interface("org.bluez.Adapter1") \
                    .call_remove_device(path)
                print(f"  removed BlueZ device {address} (bond deleted)")
            except DBusError as e:
                print(f"  remove {address}: {e}")
            return
        obj = bus.get_proxy_object(
            "org.bluez", path, await bus.introspect("org.bluez", path))
        dev = obj.get_interface("org.bluez.Device1")
        if await dev.get_paired():
            print(f"  {address} already paired")
            return
        if passkey is None:
            raise RuntimeError(f"{address} is not paired; pass --passkey N "
                               "(GET /dashauth over WiFi shows it)")
        bus.export(AGENT_PATH, Agent())
        mgr_obj = bus.get_proxy_object(
            "org.bluez", "/org/bluez",
            await bus.introspect("org.bluez", "/org/bluez"))
        mgr = mgr_obj.get_interface("org.bluez.AgentManager1")
        await mgr.call_register_agent(AGENT_PATH, "KeyboardOnly")
        try:
            print(f"  pairing with {address}…")
            await dev.call_pair()
            try:  # Device1.Bonded needs BlueZ >= 5.68
                bonded = await dev.get_bonded()
            except Exception:
                bonded = "?"
            print(f"  paired: {await dev.get_paired()}, bonded: {bonded}")
        finally:
            await mgr.call_unregister_agent(AGENT_PATH)
    finally:
        bus.disconnect()


async def run(args) -> int:
    device = await find_device(args.name, args.scan, args.adapter,
                               args.address)
    if device is None:
        return 1
    if sys.platform.startswith("linux"):
        if args.unpair:
            await bluez_pair(args.adapter, device.address, None, True)
            if args.unpair_only:
                return 0
            # A full LE scan recreates the BlueZ device as LE; returning on
            # the first hit left it paging over BR/EDR ("Page Timeout").
            kw = {"adapter": args.adapter} if args.adapter else {}
            addr = device.address
            device = next((d for d in await BleakScanner.discover(
                timeout=max(args.scan, 8.0), **kw)
                if d.address.upper() == addr.upper()), None)
            if device is None:
                return 1
        if args.passkey is not None:
            await bluez_pair(args.adapter, device.address, args.passkey,
                             False)
    elif args.passkey is not None or args.unpair:
        print("note: --passkey/--unpair work on Linux/BlueZ only; macOS "
              "shows its own pairing dialog", file=sys.stderr)
    print(f"\nconnecting to {device.name!r} {device.address}")
    kw = {"adapter": args.adapter} if args.adapter else {}
    async with BleakClient(device, services=[SVC], **kw) as client:
        dash = Dashboard(client)
        await dash.start()
        print("subscribed to RESPONSE; running calls…\n")

        lines = args.endpoints or [
            "GET /stats.json",
            "GET /level",
            "GET /txpower",
            "GET /cpufreq",
            "GET /scan",
            "GET /clone",
            "GET /devices",
            "GET /log?since=0",
            "GET /log?since=99999999",
        ]
        # Allow bare paths: prefix GET by default.
        lines = [l if " " in l else f"GET {l}" for l in lines]

        cycle = 0
        while True:
            for line in lines:
                t0 = time.perf_counter()
                try:
                    body = await dash.call(line, timeout=args.timeout)
                    dt = (time.perf_counter() - t0) * 1000
                    print(f"  {dt:6.1f}ms  {line:30s}  {len(body):5d}B  "
                          f"{fmt_preview(body)}")
                except Exception as e:
                    dt = (time.perf_counter() - t0) * 1000
                    print(f"  {dt:6.1f}ms  {line:30s}  ERR: {e}")
            if not args.watch:
                break
            cycle += 1
            print(f"--- cycle {cycle} done, sleep {args.watch}s ---")
            await asyncio.sleep(args.watch)
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("endpoints", nargs="*",
                    help="endpoint lines (default: canned probe set). "
                         "Use 'METHOD /path?args' or just '/path' for GET.")
    ap.add_argument("--name", default=None,
                    help="prefer device whose name contains this substring "
                         "(default: pick the first match)")
    ap.add_argument("--address", default=None,
                    help="connect to this BLE address (also finds a device "
                         "that does not advertise the dashboard service)")
    ap.add_argument("--adapter", default=None,
                    help="BlueZ adapter, e.g. hci0 (Linux only)")
    ap.add_argument("--passkey", type=int, default=None,
                    help="pair with this 6-digit passkey if not paired yet "
                         "(Linux/BlueZ; GET /dashauth over WiFi shows it)")
    ap.add_argument("--unpair", action="store_true",
                    help="delete the BlueZ bond first (Linux)")
    ap.add_argument("--unpair-only", action="store_true",
                    help="with --unpair: only delete the bond, then exit")
    ap.add_argument("--scan", type=float, default=5.0,
                    help="scan duration seconds")
    ap.add_argument("--timeout", type=float, default=8.0,
                    help="per-call timeout seconds")
    ap.add_argument("--watch", type=float, default=0,
                    help="repeat the call set every N seconds (0=once)")
    args = ap.parse_args()
    if args.passkey is not None and not 0 <= args.passkey <= 999999:
        ap.error("--passkey must be 0..999999")
    try:
        sys.exit(asyncio.run(run(args)))
    except KeyboardInterrupt:
        sys.exit(130)


if __name__ == "__main__":
    main()
