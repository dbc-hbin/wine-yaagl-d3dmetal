#!/usr/bin/env python3
"""Build a local ARM64 Wine + ARM64X runtime using an accepted GPTK 4b4 volume."""
import argparse
import json
import os
from pathlib import Path
import platform
import plistlib
import runpy
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS = ROOT / 'scripts'
package = runpy.run_path(str(SCRIPTS / 'stage-full-wine-runtime.py'))
stage, replace = package['stage'], package['replace']
UNIX = Path('lib/wine/aarch64-unix')
PE = Path('lib/wine/aarch64-windows')
EXTERNAL = Path('lib/external')


def run(*args, cwd=ROOT):
    subprocess.run(args, cwd=cwd, check=True)


def build(base):
    obj, host = base / 'obj', base / 'wine'
    obj.mkdir(parents=True, exist_ok=True)
    mingw = Path(os.environ['WINE_MINGW_ROOT']) / 'bin'
    os.environ['PATH'] = str(mingw) + os.pathsep + os.environ['PATH']
    os.environ.update(CC='/usr/bin/clang -arch arm64', CXX='/usr/bin/clang++ -arch arm64',
                      CFLAGS='-O2', CROSSCFLAGS='-O2', MACOSX_DEPLOYMENT_TARGET='27.0',
                      SDKROOT=subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip())
    run(ROOT / 'configure', f'--prefix={host}', '--disable-tests', '--enable-archs=aarch64,arm64ec',
        f'--with-mingw={mingw}/clang', '--with-coreaudio', '--with-cups', '--with-pthread',
        '--with-freetype', '--with-gnutls', '--with-gstreamer', '--with-ffmpeg', '--with-sdl',
        '--without-alsa', '--without-dbus', '--without-fontconfig', '--without-gphoto',
        '--without-gssapi', '--without-krb5', '--without-netapi', '--without-opengl',
        '--without-oss', '--without-pulse', '--without-sane', '--without-udev',
        '--without-usb', '--without-v4l2', '--without-wayland', '--without-x', cwd=obj)
    run('make', '-j' + os.environ.get('WINE_JOBS', str(os.cpu_count())), cwd=obj)
    run('make', 'install', cwd=obj)
    run(SCRIPTS / 'build-fsr3-lifetime.sh', base / 'fg')
    run('node', SCRIPTS / 'build-d3dmetal-sidecar.mjs', '--arm64-fsr', base / 'sidecar')


def install_graphics(tree, volume):
    redist = volume / 'redist'
    spec = stage.load_spec('4.0b4')
    spec['stock'] = {stage.SHARED_DYLIB_PATH: spec['stock'][stage.SHARED_DYLIB_PATH], **spec['arm64']}
    stage.check_stock(redist, spec, volume)
    for name in ('D3DMetal.framework', 'CrossArchitecture.framework'):
        relative = EXTERNAL / name
        stage.inventory(redist / relative, excluded=set())
        shutil.copytree(redist / relative, tree / relative, symlinks=True)
    for relative in spec['stock']:
        path = Path(relative)
        if 'CrossArchitecture.framework' not in path.parts:
            replace(redist / path, tree / path)
        if path.parent == PE and path.name != 'libcrossarchitecture.dll':
            (tree / UNIX / path.with_suffix('.so').name).symlink_to(stage.NGX_UNIX_LINK)
    for key in ('license', 'acknowledgements'):
        name = spec['release'][key]['name']
        replace(volume / name, tree / EXTERNAL / name)
    for path, target in stage.NGX_ALIASES.items():
        (tree / path.replace('x86_64-', 'aarch64-')).symlink_to(target)
    stage.check_stock(tree, spec)
    for path in (EXTERNAL / 'CrossArchitecture.framework', UNIX / 'libcrossarchitecture.so'):
        run('codesign', '--verify', '--strict', tree / path)
    # Only this distribution ships Apple's emulator. Keep Wine's no-clobber flag
    # so an explicit prefix selection still wins when wineboot updates it.
    inf = tree / 'share/wine/wine.inf'
    source = inf.read_text()
    key = r'HKLM,Software\Microsoft\Wow64\amd64,,2,"xtajit64.dll"'
    if source.count(key) != 1:
        raise ValueError('unexpected Wine ARM64EC registry defaults')
    inf.write_text(source.replace(key, key.replace('xtajit64.dll', 'libcrossarchitecture.dll')))


def install_dxr(base, tree):
    """Build the per-title D3D12 layer against this runtime's Wine headers."""
    obj = base / 'obj'
    cc = Path(os.environ['WINE_MINGW_ROOT']) / 'bin/clang'
    source = ROOT / 'dlls/d3d12'
    layer = tree / 'lib/wine/zzz-dxr'
    pe, unix = layer / PE.name, layer / UNIX.name
    pe.mkdir(parents=True)
    unix.mkdir()
    with tempfile.TemporaryDirectory(dir=base) as work:
        objects = []
        for arch in ('aarch64', 'arm64ec'):
            target = Path(work) / (arch + '.o')
            run(cc, '-target', arch + '-windows', '--no-default-config', '-O2', '-Wall', '-Werror',
                '-fno-strict-aliasing', '-D_UCRT', '-D__WINESRC__', '-D__WINE_PE_BUILD',
                '-Iinclude', '-I', ROOT / 'include', '-I', ROOT / 'include/msvcrt',
                '-c', source / 'yaagl_dxr.c', '-o', target, cwd=obj)
            objects.append(target)
        run('tools/winegcc/winegcc', '-o', pe / 'd3d12.dll', '--wine-objdir', '.',
            '--cc-cmd=' + str(cc), '-b', 'arm64ec-windows', '-marm64x', '-Wl,--wine-builtin',
            '-shared', source / 'yaagl_dxr.spec', *objects,
            'libs/winecrt0/aarch64-windows/libwinecrt0.a', 'libs/compiler-rt/aarch64-windows/libcompiler-rt.a',
            'dlls/ucrtbase/aarch64-windows/libucrtbase.a', 'dlls/kernel32/aarch64-windows/libkernel32.a',
            'dlls/ntdll/aarch64-windows/libntdll.a', '--no-default-config', '-Wl,--build-id', cwd=obj)

    # Wine selects builtins by PE export name. Register a distinct x64 guest
    # name for wineboot so the original DLL does not resolve back to the layer.
    run('tools/winebuild/winebuild', '--dll', '--fake-module', '-b', 'x86_64-windows',
        '-F', 'yaagl_gptk12.dll', '-o', tree / PE / 'yaagl_gptk12.dll', cwd=obj)
    (pe / 'yaagl_gptk12.dll').symlink_to('../../aarch64-windows/d3d12.dll')
    (unix / 'yaagl_gptk12.so').symlink_to('../../aarch64-unix/d3d12.so')


def check_loader(app):
    run('codesign', '--verify', '--strict', '-R=anchor apple generic', app)
    run('lipo', app / 'Contents/MacOS/wine', '-verify_arch', 'arm64')
    claims = subprocess.check_output(['codesign', '-d', '--entitlements', '-', '--xml', app])
    if plistlib.loads(claims).get('com.apple.developer.cross-architecture-support') is not True:
        raise ValueError('Wine loader lacks the Apple cross-architecture entitlement')


def stage_runtime(base, volume, native_fg, loader, output):
    stage.original_fg_provenance(native_fg)
    version = (ROOT / 'VERSION').read_text().strip().removeprefix('Wine version ')
    identity = f'wine-{version}-arm64-gptk4.0b4'
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        tree = Path(tmp) / 'runtime'
        # Use the complete provisioned launcher, not the ad-hoc make install bundle.
        shutil.copytree(base / 'wine', tree, symlinks=True, ignore=shutil.ignore_patterns('wine.app'))
        # Relocate the host before introducing the signed loader and Apple frameworks.
        bundle = runpy.run_path(str(SCRIPTS / 'bundle-arm64-dependencies.py'))['bundle']
        bundle(tree, base / 'obj', package['load_commands'])
        package['relocate_runtime'](tree)
        app = tree / UNIX / 'wine.app'
        shutil.copytree(loader, app, symlinks=True)
        check_loader(app)
        install_graphics(tree, volume)
        install_dxr(base, tree)
        replace(native_fg, tree / stage.PRIVATE_FG_PATH)
        replace(base / 'fg' / stage.FSR3_LIFETIME_PATH, tree / stage.FSR3_LIFETIME_PATH)
        sidecar = EXTERNAL / 'libD3DMetalSidecar.dylib'
        replace(base / 'sidecar' / sidecar.name, tree / sidecar)
        for path in ('bin/wine', 'bin/wineserver', UNIX / 'ntdll.so', UNIX / 'winemac.so', sidecar,
                     UNIX / 'amd_fidelityfx_upscaler_dx12.so', UNIX / 'amd_fidelityfx_framegeneration_dx12.so'):
            run('lipo', tree / path, '-verify_arch', 'arm64')
        (tree / 'bin/wine').rename(tree / 'bin/wine.real')
        replace(SCRIPTS / 'wine-launch-wrapper.sh', tree / 'bin/wine')
        (tree / 'bin/wine').chmod(0o755)
        info = dict(runtimeId=identity, gptkVersion='4.0b4', hostArchitecture='arm64',
                    loaderVersion=plistlib.loads((app / 'Contents/Info.plist').read_bytes())['CFBundleShortVersionString'],
                    loaderSha256=stage.digest(app / 'Contents/MacOS/wine'),
                    emulator='libcrossarchitecture.dll', fsrBridge='arm64-metalfx')
        (tree / stage.GRAPHICS_MANIFEST).write_text(json.dumps(info, indent=2) + '\n')
        run('python3', SCRIPTS / 'write-wine-runtime-manifest.py', tree, identity, 'wine-' + version)
        tree.rename(output)
    print(output / 'bin/wine')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('volume', type=Path, help='GPTK 4 beta 4 evaluation environment mount')
    parser.add_argument('--wine-loader', type=Path, required=True, help='provisioned ARM64 Wine loader bundle (wine.app)')
    parser.add_argument('--native-fg', type=Path, required=True, help='original AMD x64 FG presenter DLL')
    parser.add_argument('--accept-apple-license', action='store_true', required=True)
    parser.add_argument('--build-dir', type=Path, default=ROOT / 'build/arm64')
    args = parser.parse_args()
    base = args.build_dir.resolve()
    output = base / 'runtime'
    if platform.machine() != 'arm64' or not os.environ.get('WINE_MINGW_ROOT'):
        parser.error('run natively on Apple Silicon with WINE_MINGW_ROOT set and Bison 3 in PATH')
    if output.exists() or output.is_symlink():
        parser.error('runtime already exists; choose a fresh --build-dir')
    check_loader(args.wine_loader.resolve())
    build(base)
    stage_runtime(base, args.volume.resolve(), args.native_fg.resolve(), args.wine_loader.resolve(), output)
