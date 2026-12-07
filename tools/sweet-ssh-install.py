#!/usr/bin/env python3
"""Install SSH (dropbear), bash and toybox into a mounted iOS root.

  sudo sweet-ssh-install.py MOUNTED_ROOT TOOLS_DIR AUTHORIZED_KEY.pub

MOUNTED_ROOT is the HFS+ root mounted read-write (see sweet-root-tweaks.py);
TOOLS_DIR is the ios-tools CI artifact (bin/dropbearmulti, bin/bash,
bin/toybox, optional toybox-commands.txt). Idempotent. Installs:

  /bin/bash, /bin/sh -> bash          shell (iOS has none)
  /usr/local/bin/toybox + links       ls, cat, ps, ... (names from
                                      toybox-commands.txt; never replaces
                                      an existing file)
  /usr/local/sbin/dropbearmulti       + dropbear, dropbearkey links;
                                      /usr/local/bin/scp, dbclient links
  /etc/shells                         /bin/sh, /bin/bash
  /etc/dropbear/                      host keys made on first start (-R)
  /var/root/.ssh/authorized_keys      the given public key (key-only login)
  launchd.plist job org.sweet.dropbear
                                      dropbear -F -E -R -p 22, KeepAlive,
                                      stderr on /dev/console

The binaries are ad-hoc signed; the SWEET AMFI makes them platform binaries.
"""
import os, plistlib, shutil, stat, sys

LABEL = 'org.sweet.dropbear'
JOB_KEY = '/System/Library/LaunchDaemons/org.sweet.dropbear.plist'


def put(src, dst, mode=0o755):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    if os.path.lexists(dst):
        os.remove(dst)
    shutil.copyfile(src, dst)
    os.chmod(dst, mode)
    os.chown(dst, 0, 0)
    print('  file', dst)


def link(target, dst, replace=False):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    if os.path.lexists(dst):
        if not (replace or os.path.islink(dst)):
            print('  keep', dst, '(exists)')
            return
        os.remove(dst)
    os.symlink(target, dst)
    os.lchown(dst, 0, 0)


def main():
    root, tools, pubkey = sys.argv[1], sys.argv[2], sys.argv[3]
    if not os.path.isfile(os.path.join(root, 'System/Library/xpc/launchd.plist')):
        sys.exit(f'{root}: not an iOS root (no System/Library/xpc/launchd.plist)')
    r = lambda p: os.path.join(root, p.lstrip('/'))
    b = lambda n: os.path.join(tools, 'bin', n)

    if os.path.isfile(b('bash')):
        put(b('bash'), r('/bin/bash'))
        link('bash', r('/bin/sh'), replace=os.path.islink(r('/bin/sh')))
    put(b('dropbearmulti'), r('/usr/local/sbin/dropbearmulti'))
    for n in ('dropbear', 'dropbearkey'):
        link('dropbearmulti', r(f'/usr/local/sbin/{n}'), replace=True)
    for n in ('scp', 'dbclient'):
        link('../sbin/dropbearmulti', r(f'/usr/local/bin/{n}'), replace=True)
    if os.path.isfile(b('toybox')):
        put(b('toybox'), r('/usr/local/bin/toybox'))
        cmds = os.path.join(tools, 'toybox-commands.txt')
        names = open(cmds).read().split() if os.path.isfile(cmds) else []
        for n in names:
            if n != 'toybox' and '/' not in n:
                link('toybox', r(f'/usr/local/bin/{n}'))
        print(f'  toybox links: {len(names)}')

    with open(r('/etc/shells'), 'w') as f:
        f.write('/bin/sh\n/bin/bash\n')
    os.makedirs(r('/etc/dropbear'), exist_ok=True)
    os.chmod(r('/etc/dropbear'), 0o700)
    ssh = r('/var/root/.ssh')
    os.makedirs(ssh, exist_ok=True)
    os.chmod(ssh, 0o700)
    os.chown(ssh, 0, 0)
    ak = os.path.join(ssh, 'authorized_keys')
    key = open(pubkey).read().strip() + '\n'
    old = open(ak).read() if os.path.exists(ak) else ''
    if key not in old:
        with open(ak, 'a') as f:
            f.write(key)
    os.chmod(ak, 0o600)
    os.chown(ak, 0, 0)
    print('  authorized_keys', ak)

    lp = r('/System/Library/xpc/launchd.plist')
    with open(lp, 'rb') as f:
        plist = plistlib.load(f)
    plist['LaunchDaemons'][JOB_KEY] = {
        'Label': LABEL,
        'ProgramArguments': ['/usr/local/sbin/dropbear', '-F', '-E', '-R', '-p', '22'],
        'RunAtLoad': True,
        'KeepAlive': True,
        'UserName': 'root',
        'StandardErrorPath': '/dev/console',
        'EnvironmentVariables': {'PATH': '/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin'},
    }
    with open(lp, 'wb') as f:
        plistlib.dump(plist, f, fmt=plistlib.FMT_BINARY)
    print('  launchd job', LABEL)


if __name__ == '__main__':
    main()
