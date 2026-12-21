#!/usr/bin/env python3
"""Add the speaker boot job (org.sweet.audiod: tools/audio/audiod-boot.sh) to a copy of the phone's launchd.plist.

  launchd-add-audiod.py IN.plist OUT.plist

IN is /System/Library/xpc/launchd.plist copied off the phone (Apple's file: keep it out of git).
Install OUT there, keeping the original as launchd.plist.pre-audiod; the kernel boots with
launchd_unsecure_cache=1, so the .sig is not checked. The script, installed as
/usr/local/bin/audiod-boot.sh, waits 30 s and runs `audiod serve` (one retry); it is off with
/var/local/audiod.off. Log: /var/local/audiod-serve.log (.prev = last boot).
"""
import plistlib
import sys

KEY = '/System/Library/LaunchDaemons/org.sweet.audiod.plist'
JOB = {
    'Label': 'org.sweet.audiod',
    'ProgramArguments': ['/bin/sh', '/usr/local/bin/audiod-boot.sh'],
    'RunAtLoad': True,
    'KeepAlive': False,
    'UserName': 'root',
    'StandardErrorPath': '/dev/console',
    'EnvironmentVariables': {'PATH': '/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin'},
}


def main():
    src = open(sys.argv[1], 'rb').read()
    p = plistlib.loads(src)
    daemons = p['LaunchDaemons']
    if KEY in daemons:
        sys.exit('org.sweet.audiod is already there')
    daemons[KEY] = JOB
    out = plistlib.dumps(p, fmt=plistlib.FMT_BINARY, sort_keys=False)
    check = plistlib.loads(out)
    assert check['LaunchDaemons'][KEY]['Label'] == 'org.sweet.audiod'
    assert len(check['LaunchDaemons']) == len(plistlib.loads(src)['LaunchDaemons']) + 1
    open(sys.argv[2], 'wb').write(out)
    print(f'{sys.argv[2]}: {len(src)} -> {len(out)} bytes, {len(check["LaunchDaemons"])} jobs')


if __name__ == '__main__':
    main()
