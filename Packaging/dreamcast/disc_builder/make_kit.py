"""make_kit.py - put together the disc builder kit that players download (no game data in it).

    python make_kit.py --build <cmake build folder> --ip <IP.BIN> --tools <folder> --out <kit folder> [--exe <builder.exe>] [--zip]

--build is the Dreamcast build folder: devilutionx.elf (made into the scrambled boot file
1ST_READ.BIN with sh-elf-objcopy and scramble.py), assets/ (the engine's own data, on the disc
as devilutionx/) and mods/ (Hellfire's rules). --tools holds unpack_and_minify_mpq and flac for
the players' system (Windows: the .exe files and libFLAC.dll) and their licenses. The kit:

    build_disc.py dccdi.py dciso.py  (or the builder .exe given with --exe)
    game/     1ST_READ.BIN IP.BIN sort.txt devilutionx/ mods/
    tools/    unpack_and_minify_mpq flac
    README.txt CREDITS.md LICENSE-GPL-3.0.txt
"""
import argparse
import os
import shutil
import subprocess
import sys
import zipfile

import scramble

HERE = os.path.dirname(os.path.abspath(__file__))
DOCS = ['README.txt', 'CREDITS.md', 'LICENSE-GPL-3.0.txt']


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--build', required=True)
    ap.add_argument('--ip', required=True)
    ap.add_argument('--sort', default=os.path.join(HERE, 'sort.txt'))
    ap.add_argument('--tools', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--objcopy', default='sh-elf-objcopy')
    ap.add_argument('--exe', help='the built disc builder .exe to put in place of the scripts')
    ap.add_argument('--zip', action='store_true')
    a = ap.parse_args()

    if os.path.exists(a.out):
        shutil.rmtree(a.out)
    game = os.path.join(a.out, 'game')
    os.makedirs(game)
    raw = os.path.join(a.out, 'program.bin')
    subprocess.run([a.objcopy, '-R', '.stack', '-O', 'binary', os.path.join(a.build, 'devilutionx.elf'), raw], check=True)
    with open(raw, 'rb') as f:
        program = f.read()
    os.remove(raw)
    with open(os.path.join(game, '1ST_READ.BIN'), 'wb') as f:
        f.write(scramble.scramble(program))
    # unpacked data layout: the engine's assets sit in devilutionx/, not on the disc's root
    shutil.copytree(os.path.join(a.build, 'assets'), os.path.join(game, 'devilutionx'))
    shutil.copytree(os.path.join(a.build, 'mods'), os.path.join(game, 'mods'))
    shutil.copyfile(a.ip, os.path.join(game, 'IP.BIN'))
    shutil.copyfile(a.sort, os.path.join(game, 'sort.txt'))
    shutil.copytree(a.tools, os.path.join(a.out, 'tools'))
    if a.exe:
        shutil.copyfile(a.exe, os.path.join(a.out, os.path.basename(a.exe)))
    else:
        for name in ('build_disc.py', 'dccdi.py', 'dciso.py'):
            shutil.copyfile(os.path.join(HERE, name), os.path.join(a.out, name))
    for name in DOCS:
        shutil.copyfile(os.path.join(HERE, name), os.path.join(a.out, name))

    # nothing of Blizzard's and no test script may be in the kit
    for folder, _, names in os.walk(a.out):
        for name in names:
            low = name.lower()
            if low.endswith('.mpq') or low == 'input.txt':
                sys.exit('refusing to make the kit: %s does not belong in it' % os.path.relpath(os.path.join(folder, name), a.out))
    for part in os.listdir(game):
        if part.lower() in ('diabdat', 'hellfire'):
            sys.exit('refusing to make the kit: game data folder %s' % part)

    size = sum(os.path.getsize(os.path.join(d, n)) for d, _, ns in os.walk(a.out) for n in ns)
    print('kit: %s (%.1f MB)' % (a.out, size / 1048576))
    if a.zip:
        archive = a.out.rstrip('/\\') + '.zip'
        top = os.path.basename(a.out.rstrip('/\\'))
        with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED) as z:
            for folder, _, names in os.walk(a.out):
                for name in names:
                    path = os.path.join(folder, name)
                    z.write(path, os.path.join(top, os.path.relpath(path, a.out)))
        print('zip: %s (%.1f MB)' % (archive, os.path.getsize(archive) / 1048576))


if __name__ == '__main__':
    main()
