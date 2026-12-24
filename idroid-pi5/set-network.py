#!/usr/bin/env python3
"""Sets how macOS's network card (en0) gets its address.

macOS cannot ask the router itself: Linux holds the DHCP port, and carries macOS's connections over
its own network. ikernel answers macOS's DHCP request with the address, router and DNS servers Linux
has at that moment (kernel/dhcp.cpp), so macOS is left on "Using DHCP" and follows when Linux changes
to another network. With MACOS_DHCP=0 the present address is written into macOS's settings before it
starts instead, as iDroid's tools/fwprep/macnet.go does on a phone. A service somebody set by hand stays.

  set-network.py MACOS_ROOT [SECONDS_TO_WAIT_FOR_A_NETWORK]
"""
import ipaddress, json, os, plistlib, subprocess, sys, time

MARK, MARK_DNS = "dev.idroid.auto", "dev.idroid.auto-dns"


def ip(*a):
    return json.loads(subprocess.run(["ip", "-j", "-4", *a], capture_output=True, text=True).stdout or "[]")


def network(wait):
    end = time.time() + wait
    while True:
        for r in sorted(ip("route", "show", "default"), key=lambda r: r.get("metric", 0)):
            for l in ip("addr", "show", "dev", r["dev"], "scope", "global"):
                for a in l.get("addr_info", []):
                    if a.get("family") == "inet" and r.get("prefsrc", a["local"]) == a["local"]:
                        mask = str(ipaddress.ip_network(f"0.0.0.0/{a['prefixlen']}").netmask)
                        return a["local"], mask, r.get("gateway")
        if time.time() >= end:
            return None
        time.sleep(0.5)


def dns(router):
    out = []
    try:
        for l in open("/etc/resolv.conf"):
            p = l.split()
            if len(p) > 1 and p[0] == "nameserver" and ":" not in p[1] and not p[1].startswith("127."):
                out.append(p[1])
    except OSError:
        pass
    return out or ([router] if router else [])


def main():
    path = os.path.join(sys.argv[1], "Library/Preferences/SystemConfiguration/preferences.plist")
    if not os.path.exists(path):
        print("network: macOS has not made its settings yet; it gets them at the next start")
        return
    ask = os.environ.get("MACOS_DHCP", "1").strip() != "0"
    # With DHCP there is nothing to wait for: macOS asks until Linux has an address.
    net = network(0 if ask else float(sys.argv[2]) if len(sys.argv) > 2 else 0)
    if not net and not ask:
        print("network: the Pi has none, macOS's settings stay as they are")
        return
    addr, mask, router = net or (None, None, None)
    with open(path, "rb") as f:
        doc = plistlib.load(f)
    before = plistlib.dumps(doc)
    # en0 is the Pi's Wi-Fi when wifi-link.py works it (WIFI=1), and macOS calls it so; a name somebody gave stays.
    wifi = os.environ.get("WIFI", "1").strip() != "0"
    old, new, hardware = ("Ethernet", "Wi-Fi", "AirPort") if wifi else ("Wi-Fi", "Ethernet", "Ethernet")
    for s in doc.get("NetworkServices", {}).values():
        if s.get("Interface", {}).get("DeviceName") != "en0":
            continue
        s["Interface"].update(Hardware=hardware, UserDefinedName=new)
        if s.get("UserDefinedName") == old:
            s["UserDefinedName"] = new
        v4 = s.get("IPv4", {})
        if not (v4.get("ConfigMethod") == "DHCP" or v4.get(MARK)):
            continue
        d = s.setdefault("DNS", {})
        if ask:
            s["IPv4"] = {"ConfigMethod": "DHCP"}
            if d.get(MARK_DNS) and d.get("ServerAddresses") == d.pop(MARK_DNS):
                del d["ServerAddresses"]
            continue
        s["IPv4"] = {"ConfigMethod": "Manual", "Addresses": [addr], "SubnetMasks": [mask], MARK: True}
        if router:
            s["IPv4"]["Router"] = router
        if not d.get("ServerAddresses") or d.get("ServerAddresses") == d.get(MARK_DNS):
            d["ServerAddresses"] = d[MARK_DNS] = dns(router)
    if plistlib.dumps(doc) != before:
        st = os.stat(path)
        with open(path + ".new", "wb") as f:
            plistlib.dump(doc, f)
        os.chmod(path + ".new", st.st_mode & 0o777)
        os.chown(path + ".new", st.st_uid, st.st_gid)
        os.replace(path + ".new", path)
    print("network:", "macOS asks for its address (DHCP), now" if ask else "written into macOS's settings:", addr, mask, router, dns(router))


main()
