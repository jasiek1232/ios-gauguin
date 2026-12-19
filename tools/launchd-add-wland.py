#!/usr/bin/env python3
"""Add the Wi-Fi boot job (org.sweet.wland: `wland auto`) to a copy of the phone's launchd.plist.

  launchd-add-wland.py IN.plist OUT.plist

IN is /System/Library/xpc/launchd.plist copied off the phone (Apple's file: keep it out of git).
Install OUT there, keeping the original as launchd.plist.pre-wland; the kernel boots with
launchd_unsecure_cache=1, so the .sig is not checked. The job runs only when the ADT has a "wlan"
node (as wifid), i.e. with shim/out/gauguin-wlan.adt; `wland auto` starts once per boot and is off
with /var/local/wland.off or the boot-arg sweetwifi=0. Log: /var/local/wland.log (.prev = last boot).
"""
import plistlib
import sys

KEY = '/System/Library/LaunchDaemons/org.sweet.wland.plist'
JOB = {
    'Label': 'org.sweet.wland',
    'ProgramArguments': ['/usr/local/bin/wland', 'auto'],
    'RunAtLoad': True,
    'KeepAlive': False,
    'UserName': 'root',
    '_LimitLoadToDeviceTree': ['wlan'],
    'StandardErrorPath': '/dev/console',
    'EnvironmentVariables': {'PATH': '/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin'},
}


def main():
    src = open(sys.argv[1], 'rb').read()
    p = plistlib.loads(src)
    daemons = p['LaunchDaemons']
    if KEY in daemons:
        sys.exit('org.sweet.wland is already there')
    daemons[KEY] = JOB
    out = plistlib.dumps(p, fmt=plistlib.FMT_BINARY, sort_keys=False)
    check = plistlib.loads(out)
    assert check['LaunchDaemons'][KEY]['Label'] == 'org.sweet.wland'
    assert len(check['LaunchDaemons']) == len(plistlib.loads(src)['LaunchDaemons']) + 1
    open(sys.argv[2], 'wb').write(out)
    print(f'{sys.argv[2]}: {len(src)} -> {len(out)} bytes, {len(check["LaunchDaemons"])} jobs')


if __name__ == '__main__':
    main()
