#!/usr/bin/env python3
"""mac-admin.py ROOT DONE: makes the first macOS account (user number 501) an administrator, while macOS is not running.

System Settings and sudo then take this account's own login password. No password is read, set or changed here.
The file DONE says that it was done: who takes the right away in System Settings later keeps it that way."""
import glob, os, plistlib, sys

# Apple's set-user-id programs lost that bit when the system was unpacked; sudo, su, ps and top do not work without it
for name in ("bin/ps", "usr/bin/sudo", "usr/bin/su", "usr/bin/login", "usr/bin/newgrp", "usr/bin/crontab", "usr/bin/top", "usr/sbin/traceroute",
             "usr/sbin/traceroute6", "usr/libexec/authopen", "usr/libexec/security_authtrampoline"):
    path = os.path.join(sys.argv[1], name)
    if os.path.isfile(path) and not os.path.islink(path) and os.stat(path).st_uid == 0 and not os.stat(path).st_mode & 0o4000:
        os.chmod(path, os.stat(path).st_mode & 0o7755 | 0o4000)

if os.path.exists(sys.argv[2]): sys.exit()
done = lambda: open(sys.argv[2], "w").close()
node = os.path.join(sys.argv[1], "private/var/db/dslocal/nodes/Default")
user = next((d for d in (plistlib.load(open(p, "rb")) for p in glob.glob(node + "/users/*.plist")) if d.get("uid") == ["501"]), None)
if not user: sys.exit("no account with the number 501")
path = node + "/groups/admin.plist"
group = plistlib.load(open(path, "rb"))
want = (("users", user["name"][0]), ("groupmembers", user["generateduid"][0]))
if all(v in group.get(k, []) for k, v in want): sys.exit(done())
for k, v in want:
    if v not in group.setdefault(k, []): group[k].append(v)
st, new = os.stat(path), path + ".new"
with open(os.open(new, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600), "wb") as f: plistlib.dump(group, f, fmt=plistlib.FMT_BINARY)
os.chmod(new, st.st_mode & 0o777)
if os.geteuid() == 0: os.chown(new, st.st_uid, st.st_gid)
os.replace(new, path)
print("the account is an administrator now")
done()
