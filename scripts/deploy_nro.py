#!/usr/bin/env python3
"""Upload the NRO and TOML to a Switch FTP server (optional helper).

The NRO is uploaded to a temporary name, size-checked, then renamed, so the
console never sees a partial gta4nx.nro. Host and credentials come from
arguments or GTA4_SWITCH_HOST / GTA4_SWITCH_PORT / GTA4_SWITCH_USER /
GTA4_SWITCH_PASS. No address is stored in this repository.
"""
import argparse
import ftplib
import os
import sys
import time

REMOTE_DIR = '/switch/gta4nx'


def upload(host, port, user, password, local, remote, timeout=30):
    size = os.path.getsize(local)
    for attempt in range(1, 7):
        try:
            ftp = ftplib.FTP()
            ftp.connect(host, port, timeout=timeout)
            ftp.login(user, password)
            with open(local, 'rb') as fh:
                ftp.storbinary(f'STOR {remote}', fh, blocksize=65536)
            if int(ftp.size(remote) or -1) != size:
                raise RuntimeError('uploaded size mismatch')
            ftp.quit()
            return size
        except Exception as exc:  # retry transport errors
            print(f'upload attempt {attempt}/6 failed: {exc}', file=sys.stderr, flush=True)
            time.sleep(3)
    raise SystemExit(f'failed to upload {local} to {remote}')


def upload_atomic(host, port, user, password, local, remote):
    temp = remote + '.uploading'
    upload(host, port, user, password, local, temp)
    for attempt in range(1, 4):
        try:
            ftp = ftplib.FTP()
            ftp.connect(host, port, timeout=30)
            ftp.login(user, password)
            try:
                ftp.delete(remote)
            except ftplib.error_perm:
                pass
            ftp.rename(temp, remote)
            size = ftp.size(remote)
            ftp.quit()
            print(f'deployed {remote} ({size} bytes)')
            return
        except Exception as exc:
            print(f'rename attempt {attempt}/3 failed: {exc}', file=sys.stderr)
            time.sleep(2)
    raise SystemExit(f'failed to rename {temp} to {remote}')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--host', default=os.environ.get('GTA4_SWITCH_HOST'))
    ap.add_argument('--port', type=int, default=int(os.environ.get('GTA4_SWITCH_PORT', '5000')))
    ap.add_argument('--user', default=os.environ.get('GTA4_SWITCH_USER'))
    ap.add_argument('--password', default=os.environ.get('GTA4_SWITCH_PASS'))
    ap.add_argument('--nro', default=os.path.join('dist', 'gta4nx.nro'))
    ap.add_argument('--config', default=os.path.join('dist', 'gta4.toml'))
    a = ap.parse_args()
    for name in ('host', 'user', 'password'):
        if not getattr(a, name):
            ap.error(f'--{name} (or the matching GTA4_SWITCH_* variable) is required')
    if not os.path.isfile(a.nro):
        ap.error(f'no NRO at {a.nro}; run scripts/build.sh first')
    upload_atomic(a.host, a.port, a.user, a.password, a.nro, f'{REMOTE_DIR}/gta4nx.nro')
    if a.config and os.path.isfile(a.config):
        size = upload(a.host, a.port, a.user, a.password, a.config, f'{REMOTE_DIR}/gta4.toml', timeout=10)
        print(f'uploaded {REMOTE_DIR}/gta4.toml ({size} bytes)')


if __name__ == '__main__':
    main()
