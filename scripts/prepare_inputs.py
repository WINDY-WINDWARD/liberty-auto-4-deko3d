#!/usr/bin/env python3
"""Prepare all game-derived build inputs from the user's own game files.

Stages (all outputs stay outside the repository):
  1. Validate the USA GTA IV base executable and apply Title Update 8 (0.0.8.5).
  2. Extract the RPF AES key from the user's base executable.
  3. Run rexglue codegen and optimize the generated Switch code.
  4. Extract every Xenos shader container and build the deko3d shader package.
  5. Install the results into the prepared upstream work tree.

Usage:
  python3 scripts/prepare_inputs.py --iso game.iso --tu8 default.xexp
  python3 scripts/prepare_inputs.py --game-dir extracted_game --tu8 default.xexp
Inputs may also be placed in inputs/ or named by GTA4_ISO / GTA4_GAME_DIR / GTA4_TU8.
"""
import argparse
import glob
import json
import os
import shutil
import subprocess
import sys
import time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_WORK = os.environ.get('GTA4_WORK_DIR') or os.path.join(
    os.path.expanduser('~'), '.cache', 'liberty-auto-4-deko3d')


def log(msg):
    print(f'== {msg}', flush=True)


def run(cmd, *, cwd=None, env=None, log_path=None):
    cmd = [str(c) for c in cmd]
    if log_path:
        with open(log_path, 'w', encoding='utf-8', errors='replace') as out:
            p = subprocess.run(cmd, cwd=cwd, env=env, stdout=out, stderr=subprocess.STDOUT, text=True)
        if p.returncode != 0:
            tail = []
            try:
                with open(log_path, encoding='utf-8', errors='replace') as f:
                    tail = f.readlines()[-30:]
            except OSError:
                pass
            sys.stderr.write(''.join(tail))
            raise SystemExit(f'command failed ({p.returncode}): {" ".join(cmd)}\nlog: {log_path}')
        return p
    p = subprocess.run(cmd, cwd=cwd, env=env, text=True)
    if p.returncode != 0:
        raise SystemExit(f'command failed ({p.returncode}): {" ".join(cmd)}')
    return p


def find_input(value, patterns, label):
    if value:
        if os.path.exists(value):
            return os.path.abspath(value)
        raise SystemExit(f'{label} not found: {value}')
    found = []
    for pat in patterns:
        found += [p for p in glob.glob(os.path.join(REPO, 'inputs', pat)) if os.path.isfile(p)]
    if len(found) == 1:
        return os.path.abspath(found[0])
    if len(found) > 1:
        raise SystemExit(f'multiple {label} candidates in inputs/: {", ".join(found)}; pass the path explicitly')
    return None


def ensure_dir(path):
    os.makedirs(path, exist_ok=True)
    return path


def extract_containers(upstream, game, patched_image, update_dir, out_dir):
    """Write unique valid shader containers and a manifest from the user's files."""
    sys.path.insert(0, os.path.join(
        upstream, 'glue', 'rexglue-sdk-main', 'gta4-recomp', 'renut', 'deko3d_tools'))
    import gta4_xbox_data as xd
    import gta4_fxc_shaders as fx
    key_path = os.path.join(upstream, 'LibertyRecompLib', 'aes_key.bin')
    key = open(key_path, 'rb').read()
    if len(key) != 32:
        raise SystemExit(f'{key_path}: expected a 32-byte RPF AES key')
    common = os.path.join(game, 'common.rpf')
    if not os.path.isfile(common):
        raise SystemExit(f'missing {common}; is this a complete Xbox 360 GTA IV disc?')
    rows = []
    rpf = xd.RpfArchive(open(common, 'rb').read(), key, 'common.rpf')
    fxc = 0
    for entry in rpf.files():
        if entry.name.lower().endswith('.fxc'):
            fx.scan(rpf.read(entry), 'common.rpf', entry.path, rows)
            fxc += 1
    fx.scan(open(patched_image, 'rb').read(), 'default_v8.xex', 'image', rows)
    update_fxc = 0
    for root, _dirs, files in os.walk(update_dir):
        for name in sorted(files):
            if name.lower().endswith('.fxc'):
                path = os.path.join(root, name)
                rel = os.path.relpath(path, update_dir)
                fx.scan(open(path, 'rb').read(), 'title-update', rel, rows)
                update_fxc += 1
    containers = ensure_dir(os.path.join(out_dir, 'containers'))
    for name in os.listdir(containers):
        os.unlink(os.path.join(containers, name))
    written = set()
    with open(os.path.join(out_dir, 'manifest.tsv'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('\t'.join(fx.MANIFEST_FIELDS) + '\n')
        for row in rows:
            f.write('\t'.join(str(row.get(k, '')) for k in fx.MANIFEST_FIELDS) + '\n')
            if row['verdict'] == 'ok' and row['hash'] not in written:
                written.add(row['hash'])
                with open(os.path.join(containers, f"{row['hash']}.{row['stage']}.bin"), 'wb') as c:
                    c.write(row['blob'])
    print(f'   containers: {len(written)} unique from {fxc} common.rpf effects, '
          f'patched base image, and {update_fxc} title-update effects', flush=True)
    if len(written) < 1435:
        raise SystemExit(
            f'expected 1435 shader containers, found {len(written)}. Supply the complete extracted '
            'Title Update 8 payload (default.xexp plus its shaders/*.fxc files) with --update-dir.')
    return len(written)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--work', default=DEFAULT_WORK)
    ap.add_argument('--upstream')
    ap.add_argument('--tools')
    ap.add_argument('--iso')
    ap.add_argument('--game-dir')
    ap.add_argument('--tu8', help='raw default.xexp or extracted Title Update 8 directory')
    ap.add_argument('--update-dir', help='extracted Title Update 8 payload directory (default.xexp + shaders/)')
    ap.add_argument('--optional-assets', help='directory with optional font_atlases/ and private/button_prompts/')
    ap.add_argument('--force', action='store_true', help='regenerate even if the ready stamp exists')
    ap.add_argument('--jobs', type=int, default=max(1, (os.cpu_count() or 4) - 2))
    a = ap.parse_args()

    work = os.path.abspath(a.work)
    upstream = os.path.abspath(a.upstream or os.path.join(work, 'upstream'))
    tools = os.path.abspath(a.tools or os.path.join(work, 'tools'))
    state = ensure_dir(os.path.join(work, 'state'))
    stamp = os.path.join(state, 'inputs-ok')
    recomp = os.path.join(upstream, 'glue', 'rexglue-sdk-main', 'gta4-recomp')
    required = [
        os.path.join(recomp, 'assets', 'default_v8.xex'),
        os.path.join(recomp, 'generated', 'sources.cmake'),
        os.path.join(recomp, 'generated', 'gta4_recomp.0.cpp'),
        os.path.join(recomp, 'renut_shaders', 'shader_cache_switch.cpp'),
        os.path.join(recomp, 'renut_shaders', 'deko3d_glsl_switch.cpp'),
        os.path.join(recomp, 'renut_shaders', 'deko3d_glsl.bin'),
        os.path.join(upstream, 'LibertyRecompLib', 'aes_key.bin'),
    ]
    if not a.force and os.path.isfile(stamp) and all(os.path.isfile(p) for p in required):
        print('prepare_inputs: inputs are already prepared (use --force to regenerate)')
        return
    if not os.path.isfile(os.path.join(work, 'state', 'setup-ok')):
        raise SystemExit('work tree is not set up; run scripts/setup.sh first')
    for p in (os.path.join(tools, x) for x in ('rexglue', 'xenosrecomp', 'spirv-cross', 'uam', 'extract-xiso', 'liblzxdelta.so')):
        if not os.path.isfile(p):
            raise SystemExit(f'missing host tool {p}; rerun scripts/setup.sh')

    started = time.time()
    game_dir = find_input(a.game_dir or os.environ.get('GTA4_GAME_DIR'), [], 'game directory')
    iso = find_input(a.iso or os.environ.get('GTA4_ISO'), ['*.iso', '*.ISO'], 'game ISO')
    tu_arg = a.tu8 or os.environ.get('GTA4_TU8')
    update_dir = a.update_dir or os.environ.get('GTA4_UPDATE_DIR')
    if tu_arg and os.path.isdir(tu_arg):
        update_dir = update_dir or tu_arg
        tu_arg = None
    if update_dir:
        update_dir = os.path.abspath(update_dir)
        if not os.path.isdir(update_dir):
            raise SystemExit(f'Title Update directory not found: {update_dir}')
    else:
        for candidate in (os.path.join(REPO, 'inputs', 'tu8'), os.path.join(REPO, 'inputs', 'update')):
            if os.path.isdir(candidate):
                update_dir = candidate
                break
    if not tu_arg and update_dir:
        found_xexp = glob.glob(os.path.join(update_dir, '**', 'default.xexp'), recursive=True)
        if len(found_xexp) == 1:
            tu_arg = found_xexp[0]
        elif len(found_xexp) > 1:
            raise SystemExit(f'multiple default.xexp files under {update_dir}; pass the raw file with --tu8')
    if not tu_arg:
        tu_arg = find_input(None, ['*.xexp', 'default.xexp'], 'Title Update 8 XEXP')
    if game_dir is None:
        if iso is None:
            raise SystemExit('no base game supplied: pass --iso or --game-dir (or place game.iso in inputs/)')
        target = os.path.join(work, 'game')
        if not os.path.isfile(os.path.join(target, 'default.xex')):
            log('Extract the base-game ISO')
            ensure_dir(target)
            run([os.path.join(tools, 'extract-xiso'), '-x', iso, '-d', target])
        game_dir = target
    if not os.path.isfile(os.path.join(game_dir, 'default.xex')):
        raise SystemExit(f'{game_dir} has no default.xex')
    if tu_arg is None:
        raise SystemExit(
            'no Title Update 8 supplied. Extract the Title Update 8 package and pass its directory '
            'with --tu8 <dir> or --update-dir <dir> (it must contain default.xexp and shaders/*.fxc)')
    tu8 = os.path.abspath(tu_arg)
    if not os.path.isfile(tu8):
        raise SystemExit(f'Title Update 8 XEXP not found: {tu8}')
    if not tu8.lower().endswith('.xexp'):
        raise SystemExit('pass the raw default.xexp from the Title Update 8 package (see docs/BUILDING.md)')
    if not update_dir or not os.path.isdir(update_dir):
        raise SystemExit(
            'the Title Update 8 shader files are missing. Pass the complete extracted Title Update 8 '
            'directory with --tu8 <dir> or --update-dir <dir> (it contains default.xexp and shaders/)')

    log('Apply Title Update 8 to the user executable and extract the RPF key')
    assets = ensure_dir(os.path.join(recomp, 'assets'))
    patched_xex = os.path.join(assets, 'default_v8.xex')
    patched_img = os.path.join(state, 'default_v8.img')
    run([sys.executable, os.path.join(REPO, 'scripts', 'xexp_patch.py'),
         '--base', os.path.join(game_dir, 'default.xex'), '--xexp', tu8,
         '--out', patched_xex, '--save-img', patched_img,
         '--key-out', os.path.join(upstream, 'LibertyRecompLib', 'aes_key.bin'),
         '--lib', os.path.join(tools, 'liblzxdelta.so'),
         '--data-dir', os.path.join(recomp, 'renut', 'deko3d_tools')])

    log('Run rexglue codegen')
    stage = os.path.join(work, 'codegen')
    shutil.rmtree(stage, ignore_errors=True)
    ensure_dir(os.path.join(stage, 'assets'))
    shutil.copy2(patched_xex, os.path.join(stage, 'assets', 'default_v8.xex'))
    for name in ('gta4_manifest.toml', 'gta4_config.toml'):
        shutil.copy2(os.path.join(upstream, 'glue', 'rexglue-sdk-main', 'gta4-recomp', name),
                     os.path.join(stage, name))
    stage_cfg = os.path.join(stage, 'gta4_config.toml')
    run([sys.executable, os.path.join(REPO, 'scripts', 'codegen_config.py'), stage_cfg, stage_cfg])
    shutil.copy2(stage_cfg, os.path.join(upstream, 'glue', 'rexglue-sdk-main', 'gta4-recomp', 'gta4_config.toml'))
    run([os.path.join(tools, 'rexglue'), 'codegen', 'gta4_manifest.toml'], cwd=stage,
        log_path=os.path.join(state, 'codegen.log'))
    generated = os.path.join(recomp, 'generated')
    shutil.rmtree(generated, ignore_errors=True)
    shutil.copytree(os.path.join(stage, 'generated'), generated)
    if not os.path.isfile(os.path.join(generated, 'sources.cmake')):
        raise SystemExit('codegen did not produce generated/sources.cmake')
    check = subprocess.run([sys.executable, os.path.join(REPO, 'scripts', 'check_generated_locals.py'), generated],
                           text=True)
    if check.returncode != 0:
        raise SystemExit('generated local register check failed')

    log('Apply Switch codegen fixes and optimizations')
    run(['git', '-C', upstream, 'apply', '--whitespace=nowarn',
         os.path.join(REPO, 'patches', 'generated-switch.patch')])
    register = os.path.join(generated, 'gta4_register.cpp')
    text = open(register, encoding='utf-8').read()
    if not text.startswith('#pragma GCC optimize("O0")'):
        open(register, 'w', encoding='utf-8', newline='\n').write('#pragma GCC optimize("O0")\n' + text)
    p = subprocess.run([sys.executable, os.path.join(REPO, 'scripts', 'optimize_generated.py'), recomp, upstream],
                       text=True)
    if p.returncode != 0:
        raise SystemExit('generated-code optimization failed')
    log('Apply Switch store-card marks to the generated code')
    run([sys.executable, os.path.join(REPO, 'scripts', 'store_cards_generated.py'), generated])
    print(f'   generated files: {len(os.listdir(generated))}', flush=True)

    log('Extract shader containers from the user files')
    shaders = ensure_dir(os.path.join(work, 'shaders'))
    n_containers = extract_containers(upstream, game_dir, patched_img, update_dir, shaders)

    log('Translate shaders with XenosRecomp')
    spirv = ensure_dir(os.path.join(shaders, 'spirv'))
    for name in os.listdir(spirv):
        os.unlink(os.path.join(spirv, name))
    pc_out = ensure_dir(os.path.join(shaders, 'pc', 'renut_gpu'))
    env = os.environ.copy()
    dxc_lib = os.path.join(upstream, 'thirdparty', 'renut', 'reblue-XenosRecomp',
                           'thirdparty', 'dxc-bin', 'lib', 'x64')
    env['LD_LIBRARY_PATH'] = dxc_lib + (':' + env['LD_LIBRARY_PATH'] if env.get('LD_LIBRARY_PATH') else '')
    env['BANJO_DEKO3D_SPIRV_DIR'] = spirv
    run([os.path.join(tools, 'xenosrecomp'),
         os.path.join(shaders, 'containers'),
         os.path.join(pc_out, 'shader_cache.cpp'),
         os.path.join(upstream, 'thirdparty', 'renut', 'reblue-XenosRecomp', 'XenosRecomp', 'shader_common.h')],
        env=env, log_path=os.path.join(state, 'xenosrecomp.log'))
    failed = [n for n in os.listdir(spirv) if n.endswith('.fail')]
    if failed:
        raise SystemExit(f'XenosRecomp failed for {len(failed)} shaders: {failed[:10]}')
    print(f'   SPIR-V files: {len(os.listdir(spirv))}', flush=True)

    log('Build the deko3d GLSL package')
    tools_py = os.path.join(recomp, 'renut', 'deko3d_tools')
    deko = os.path.join(shaders, 'deko3d')
    shutil.rmtree(deko, ignore_errors=True)
    run([sys.executable, os.path.join(tools_py, 'deko3d_shaders.py'),
         '--spirv', spirv, '--out', deko, '--jobs', str(a.jobs), '--no-uam',
         '--spirv-cross', os.path.join(tools, 'spirv-cross')],
        log_path=os.path.join(state, 'deko3d_shaders.log'))
    # GTA IV renders below 720p internal (540p: RenderScale code 3, shader_common.h
    # renutTextureScale 0.75). Leave scale1/fragscale off so the shaders keep the
    # runtime resolution scale and the package reports PackageScales() true.
    glsl_passes = ('alpha,tess,bonerow,vszero,vsout,pszero,pred,predmul,sext,bool01,sel,'
                   'alphamask,earlyhoist,ifmerge,dowhile,selsame,deadcomp,guardsel,lightbranch,'
                   'nullps,txq,earlyz,gpr32,bonesel,aw4')
    run([sys.executable, os.path.join(tools_py, 'deko3d_glsl_opt.py'),
         '--in', os.path.join(deko, 'glsl'), '--out', os.path.join(deko, 'glsl_opt'),
         '--passes', glsl_passes,
         '--check', '--jobs', str(a.jobs), '--uam', os.path.join(tools, 'uam')],
        log_path=os.path.join(state, 'deko3d_glsl_opt.log'))
    dest = ensure_dir(os.path.join(recomp, 'renut_shaders'))
    zstd = shutil.which('zstd')
    if not zstd:
        raise SystemExit('zstd CLI not found')
    run([sys.executable, os.path.join(tools_py, 'deko3d_shader_package.py'),
         '--glsl', os.path.join(deko, 'glsl_opt'), '--out', dest, '--zstd', zstd],
        log_path=os.path.join(state, 'deko3d_shader_package.log'))
    run([sys.executable, os.path.join(recomp, 'renut', 'renut_switch_shader_cache.py'),
         '--pc', os.path.join(shaders, 'pc'), '--out', dest],
        log_path=os.path.join(state, 'renut_switch_shader_cache.log'))

    optional = a.optional_assets or os.path.join(REPO, 'inputs', 'assets')
    if os.path.isdir(optional):
        log('Install optional user-supplied resources')
        for sub in ('font_atlases', 'private/button_prompts'):
            src = os.path.join(optional, sub)
            if os.path.isdir(src):
                dst = os.path.join(upstream, 'LibertyRecompLib', sub)
                shutil.copytree(src, dst, dirs_exist_ok=True)
                print(f'   installed optional {sub}')

    meta = {
        'base_default_xex': os.path.join(game_dir, 'default.xex'),
        'title_update': tu8,
        'containers': n_containers,
        'seconds': round(time.time() - started, 1),
    }
    with open(stamp, 'w', encoding='utf-8') as f:
        json.dump(meta, f, indent=2)
    log(f'Inputs ready in {meta["seconds"]} s ({n_containers} shaders)')


if __name__ == '__main__':
    main()
