#!/usr/bin/env python3
"""Apply the port's GTA IV ReXGlue codegen settings to a gta4_config.toml.

The upstream config is the base. This adds:
  - non_argument_as_local = true (r0, r2, r11, r12 and f0 as C++ locals).
  - share_registers for functions that read one of those registers before
    writing it (their caller passes values in them; the generated body must
    keep them in ctx).
  - sync_registers for the strong hand-written REX_FUNC overrides in
    src/switch_audio_fast.cpp (their bodies read and write ctx.r11/r12, so
    generated callers must copy their local copies into ctx around the call).

Usage: codegen_config.py <input.toml> <output.toml>
"""
import re
import sys

# Functions whose generated body reads r11 or r12 before writing it (from
# read-before-write scan of the generated code). Entries already marked
# share_registers in the upstream config are harmless to list again.
SHARE = [
    0x8219AD04,
    0x82A020D4,
    0x82A031C8,
    0x82A031E8,
    0x82A03BA4,
    0x82A03BC4,
    0x82A04D18,
    0x82A0AA98,
    0x82A0AAB8,
    0x82A0AD54,
    0x82A0AD80,
    0x82A0AFEC,
    0x82A0B00C,
    0x82A0C124,
    0x82A0C144,
    0x82A0CF7C,
    0x82A0CF9C,
    0x82A0F52C,
    0x82A0F54C,
    0x82A10C88,
    0x82A10CA8,
    0x82A179EC,
    0x82A17A14,
    0x82A17CD4,
    0x82A17CFC,
    0x82A1856C,
    0x82A1858C,
]

# Strong REX_FUNC replacements in src/switch_audio_fast.cpp.
SYNC = [
    0x821997F8,
    0x821B0310,
    0x829321A0,
    0x82934F00,
    0x82935BD0,
    0x82936CE0,
]


def set_root_bool(cfg: str, key: str, value: bool) -> str:
    pattern = re.compile(r"^%s\s*=\s*(?:true|false)\s*$" % re.escape(key), re.M)
    replacement = "%s = %s" % (key, "true" if value else "false")
    cfg, count = pattern.subn(replacement, cfg, count=1)
    if count != 1:
        raise SystemExit("codegen_config: root key %s not found or repeated" % key)
    return cfg


def mark(cfg: str, address: int, flag: str) -> str:
    key = '"0x%08X"' % address
    pattern = re.compile(r"^" + re.escape(key) + r"\s*=\s*\{([^}\n]*)\}", re.M)
    match = pattern.search(cfg)
    if match:
        inner = match.group(1).strip()
        if flag not in inner:
            inner = (inner + ", " if inner else "") + flag + " = true"
            cfg = cfg[:match.start()] + "%s = { %s }" % (key, inner) + cfg[match.end():]
        return cfg
    # Insert at the start of [functions], keeping the existing comment.
    header = "[functions]\n"
    at = cfg.find(header)
    if at < 0:
        raise SystemExit("codegen_config: [functions] section not found")
    at += len(header)
    return cfg[:at] + "%s = { %s = true }\n" % (key, flag) + cfg[at:]


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    src, dst = sys.argv[1], sys.argv[2]
    cfg = open(src, encoding="utf-8").read()
    cfg = set_root_bool(cfg, "non_argument_as_local", True)
    # volatile_as_local localizes r3-r10/r1/r13 with a full ctx write/reload around
    # every call; it grows the generated C++ about 24% and is not used here.
    cfg = set_root_bool(cfg, "volatile_as_local", False)
    for address in SHARE:
        cfg = mark(cfg, address, "share_registers")
    for address in SYNC:
        cfg = mark(cfg, address, "sync_registers")
    with open(dst, "w", encoding="utf-8", newline="\n") as f:
        f.write(cfg)
    print("codegen_config: non_argument_as_local=true, %d share, %d sync marks" %
          (len(SHARE), len(SYNC)))


if __name__ == "__main__":
    main()
