#!/usr/bin/env python3
"""Verify that the repository contains only source, documentation and config.

Checks:
  - no tracked/working game assets, executable binaries, archives, or images;
  - no generated game source, shader caches, keys, or build outputs;
  - no local user paths, hard-coded LAN addresses, or known game-key bytes;
  - required files and overlay-deletion entries are present and consistent.
Exit code 0 means clean.
"""
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FORBIDDEN_DIRS = (
    'dist/', 'inputs/', '.work/',
    'overlay/glue/rexglue-sdk-main/gta4-recomp/generated/',
    'overlay/glue/rexglue-sdk-main/gta4-recomp/renut_shaders/',
    'overlay/renut_private/',
)
FORBIDDEN_EXT = {
    '.nro', '.elf', '.nsp', '.xci', '.nca', '.xex', '.xexp', '.iso', '.img',
    '.rpf', '.wad', '.dds', '.xtd', '.bin', '.so', '.dll', '.exe', '.a',
    '.lib', '.o', '.obj', '.zip', '.7z', '.gz', '.tar', '.dylib', '.ttf',
    '.otf', '.png', '.jpg', '.jpeg', '.pbm', '.svg', '.ico', '.db', '.sqlite',
}
MAGIC = (b'\x7fELF', b'MZ', b'PK\x03\x04', b'XEX2', b'GDFX', b'CON ')
TEXT_EXT = {
    '.md', '.txt', '.py', '.sh', '.ps1', '.cmake', '.toml', '.patch', '.json',
    '.yml', '.yaml', '.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp', '.inc',
    '.inl', '.inja', '.cmake', '.gitignore', '.editorconfig',
}
CONTENT_PATTERNS = [
    ('local path', re.compile(r'F:[\\/]+recomps|/root/switchdev|/mnt/f/recomps|C:[\\/]+Users[\\/]+karth')),
    ('LAN address', re.compile(r'\b192\.168\.\d+\.\d+\b')),
    ('game key bytes', re.compile(r'1ab56fed7ec3ff01227b691533975dce47d769653ff775426a96cd6d5307565d', re.I)),
    ('unresolved placeholder', re.compile(r'TODO_ADD|CHANGEME_ME')),
]
REQUIRED = [
    'README.md', 'CONTRIBUTING.md', 'LICENSE', 'THIRD_PARTY_NOTICES.md',
    'config/gta4.toml', 'overlay-deletions.txt',
    'scripts/setup.sh', 'scripts/prepare_inputs.py', 'scripts/prepare_inputs.sh',
    'scripts/build.sh', 'scripts/xexp_patch.py', 'scripts/deploy_nro.py',
    'scripts/verify_repo.py', 'docs/BUILDING.md', 'docs/INPUTS.md',
    'docs/INSTALL.md', 'docs/ARCHITECTURE.md', 'docs/TESTING.md',
]
MUST_DELETE = [
    'LibertyRecompLib/aes_key.bin',
    'LibertyRecompLib/font_atlases/font1.png',
    'LibertyRecompLib/font_atlases/tlad/font1.png',
    'LibertyRecompLib/font_atlases/tbogt/font1.png',
    'LibertyRecompLib/shader/shader_cache.cpp',
    'LibertyRecompLib/shader/postprocess_cache.cpp',
]


def files():
    if os.path.isdir(os.path.join(ROOT, '.git')):
        out = subprocess.check_output(['git', '-C', ROOT, 'ls-files', '-z']).split(b'\0')
        listed = [p.decode('utf-8', 'replace') for p in out if p]
        # Also scan uncommitted overlay files in the working tree.
        for base, dirs, names in os.walk(os.path.join(ROOT, 'overlay')):
            for n in names:
                rel = os.path.relpath(os.path.join(base, n), ROOT).replace(os.sep, '/')
                if rel not in listed:
                    listed.append(rel)
        return sorted(set(listed))
    listed = []
    for base, dirs, names in os.walk(ROOT):
        dirs[:] = [d for d in dirs if d not in ('.git', '__pycache__', 'dist', 'inputs', '.work')]
        for n in names:
            listed.append(os.path.relpath(os.path.join(base, n), ROOT).replace(os.sep, '/'))
    return sorted(listed)


def main():
    errors = []
    warnings = []
    all_files = files()
    for rel in all_files:
        p = os.path.join(ROOT, rel)
        if not os.path.isfile(p):
            continue
        low = rel.lower()
        if any(rel == d.rstrip('/') or rel.startswith(d) for d in FORBIDDEN_DIRS):
            errors.append(f'generated/game path in repository: {rel}')
        ext = os.path.splitext(low)[1]
        if ext in FORBIDDEN_EXT:
            errors.append(f'forbidden file type: {rel}')
        try:
            with open(p, 'rb') as f:
                head = f.read(8)
        except OSError as exc:
            errors.append(f'unreadable: {rel}: {exc}')
            continue
        if any(head.startswith(m) for m in MAGIC):
            errors.append(f'binary/archive magic {head[:4]!r}: {rel}')
        if rel != 'scripts/verify_repo.py' and (ext in TEXT_EXT or '.' not in os.path.basename(rel)):
            try:
                if os.path.getsize(p) <= 5 * 1024 * 1024:
                    text = open(p, encoding='utf-8', errors='ignore').read()
                    for label, pat in CONTENT_PATTERNS:
                        m = pat.search(text)
                        if m:
                            line = text.count('\n', 0, m.start()) + 1
                            errors.append(f'{label} in {rel}:{line}')
            except OSError:
                pass
    for rel in REQUIRED:
        if not os.path.isfile(os.path.join(ROOT, rel)):
            errors.append(f'missing required file: {rel}')
    dels = []
    dpath = os.path.join(ROOT, 'overlay-deletions.txt')
    if os.path.isfile(dpath):
        dels = [l.strip() for l in open(dpath, encoding='utf-8') if l.strip() and not l.startswith('#')]
        for must in MUST_DELETE:
            if must not in dels:
                errors.append(f'overlay-deletions.txt must remove {must}')
        for rel in dels:
            if os.path.exists(os.path.join(ROOT, 'overlay', rel)):
                errors.append(f'deleted upstream path also present in overlay: {rel}')
        if len(dels) != len(set(dels)):
            errors.append('overlay-deletions.txt contains duplicate entries')
    for rel in ('scripts/setup.sh', 'scripts/build.sh', 'scripts/prepare_inputs.sh'):
        if os.path.isfile(os.path.join(ROOT, rel)):
            r = subprocess.run(['bash', '-n', os.path.join(ROOT, rel)], capture_output=True, text=True)
            if r.returncode:
                errors.append(f'bash syntax error in {rel}: {r.stderr.strip()}')
    for rel in all_files:
        if rel.startswith('scripts/') and rel.endswith('.py'):
            try:
                compile(open(os.path.join(ROOT, rel), encoding='utf-8').read(), rel, 'exec')
            except SyntaxError as exc:
                errors.append(f'python syntax error in {rel}: {exc}')
    if errors:
        print(f'FAIL: {len(errors)} issue(s)')
        for e in errors:
            print('  -', e)
        return 1
    print(f'OK: {len(all_files)} files checked; no game data, binaries, local paths, or LAN addresses found')
    for w in warnings:
        print('warning:', w)
    return 0


if __name__ == '__main__':
    sys.exit(main())
