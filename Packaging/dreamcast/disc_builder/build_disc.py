"""build_disc.py - make the DevilutionX Dreamcast Ultimate disc image from your own copy of Diablo.

    build_disc.py                                  window (pick the folder, press Build)
    build_disc.py --game "C:\\GOG Games\\Diablo" --out devilutionx-dc.cdi [--no-hellfire] [--keep-work]

Needs DIABDAT.MPQ (the GOG release or the original CD), and for Hellfire hellfire.mpq, hfmonk.mpq,
hfmusic.mpq and hfvoice.mpq (in the same folder or a "hellfire" folder beside it). The game's
own files come with this kit (game/); Blizzard's data never does, it is read from your copy.

Steps: unpack and convert the archives (unpack_and_minify_mpq, DevilutionX's official tool),
speech to lossless FLAC (flac), the disc's file system with the game's file index (dciso.py),
then the .cdi image (dccdi.py). The result is the same disc as the project's own test discs.
"""
import argparse
import concurrent.futures
import csv
import hashlib
import os
import shutil
import subprocess
import sys
import threading

import dccdi
import dciso

DISC_SECTORS = 348300   # what fits on an 80 minute CD-R after the audio session
HELLFIRE_MPQS = ['hellfire.mpq', 'hfmonk.mpq', 'hfmusic.mpq', 'hfvoice.mpq']
KNOWN_MD5 = {
    'diabdat.mpq': {'011bc6518e6166206231080a4440b373'},
    'hellfire.mpq': {'c996bd970df13ea7aa5e2417f8e78b9f'},
    'hfmonk.mpq': {'5a6b8f1ef6d505d469c31aef6e48e89d'},
    'hfmusic.mpq': {'5f79b271b4a291fc8968df7e8aa80d52'},
    'hfvoice.mpq': {'6ae6ce3e89ece92c1e3e912a91d0b186'},
}
GOG_PLACES = [
    r'C:\Program Files (x86)\GOG Galaxy\Games\Diablo',
    r'C:\GOG Games\Diablo',
    r'C:\Program Files (x86)\GOG.com\Diablo',
]


class BuildError(Exception):
    pass


def kit_dir():
    if getattr(sys, 'frozen', False):
        # the Mac app carries game/ and tools/ inside itself; the Windows kit has them beside the .exe
        inside = getattr(sys, '_MEIPASS', '')
        if inside and os.path.isdir(os.path.join(inside, 'game')):
            return inside
        return os.path.dirname(sys.executable)
    return os.path.dirname(os.path.abspath(__file__))


def find_tool(name):
    exe = name + ('.exe' if os.name == 'nt' else '')
    for folder in (os.path.join(kit_dir(), 'tools'), kit_dir()):
        path = os.path.join(folder, exe)
        if os.path.isfile(path):
            return path
    return shutil.which(name)


def find_file(folder, name):
    """Case-insensitive look for name in folder."""
    if not os.path.isdir(folder):
        return None
    for entry in os.listdir(folder):
        if entry.lower() == name:
            return os.path.join(folder, entry)
    return None


def find_mpqs(game):
    diabdat = find_file(game, 'diabdat.mpq')
    if not diabdat:
        raise BuildError('DIABDAT.MPQ is not in ' + game)
    hellfire = []
    for place in (game, os.path.join(game, 'hellfire')):
        found = [find_file(place, name) for name in HELLFIRE_MPQS]
        if all(found):
            hellfire = found
            break
    return diabdat, hellfire


def guess_game_folder():
    for place in GOG_PLACES:
        if find_file(place, 'diabdat.mpq'):
            return place
    return ''


def md5(path):
    h = hashlib.md5()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def run(args, log):
    flags = getattr(subprocess, 'CREATE_NO_WINDOW', 0)
    result = subprocess.run(args, capture_output=True, text=True, creationflags=flags)
    if result.returncode != 0:
        log((result.stdout + result.stderr).strip())
        raise BuildError('%s failed (exit %d)' % (os.path.basename(args[0]), result.returncode))


def speech_paths(game_files):
    """Lower-case data paths of the Stream-flagged sounds (speech): these go on the disc as FLAC."""
    result = set()
    for tsv in ('devilutionx/txtdata/sound/effects.tsv', 'mods/Hellfire/txtdata/sound/effects.tsv'):
        path = os.path.join(game_files, tsv)
        if not os.path.exists(path):
            continue
        with open(path, encoding='utf-8') as f:
            for row in csv.DictReader(f, delimiter='\t'):
                if 'Stream' in (row.get('flags') or ''):
                    result.add((row.get('path') or '').replace('\\', '/').lower())
    return result


def encode_flac(flac, ffmpeg, src, dst):
    if flac:
        args = [flac, '-8', '--silent', '--force', '--no-padding', '--no-seektable', '-o', dst, src]
    else:
        args = [ffmpeg, '-v', 'error', '-y', '-i', src, '-c:a', 'flac', '-compression_level', '8', dst]
    flags = getattr(subprocess, 'CREATE_NO_WINDOW', 0)
    result = subprocess.run(args, capture_output=True, text=True, creationflags=flags)
    if result.returncode != 0:
        raise BuildError('could not encode %s: %s' % (src, result.stderr.strip()))


def build(game, out, hellfire=True, keep_work=False, log=print, progress=lambda part, frac: None):
    game_files = os.path.join(kit_dir(), 'game')
    if not os.path.isfile(os.path.join(game_files, '1ST_READ.BIN')):
        raise BuildError('the kit\'s game folder is missing (expected %s)' % game_files)
    unpacker = find_tool('unpack_and_minify_mpq')
    flac, ffmpeg = find_tool('flac'), find_tool('ffmpeg')
    if not unpacker:
        raise BuildError('unpack_and_minify_mpq was not found (put it in the kit\'s tools folder or on PATH)')
    if not flac and not ffmpeg:
        raise BuildError('flac was not found (put it in the kit\'s tools folder or on PATH)')

    diabdat, hf = find_mpqs(game)
    if hellfire and not hf:
        log('Hellfire archives not found: making a Diablo-only disc.')
    if not hellfire:
        hf = []
    log('Checking your archives...')
    for path in [diabdat] + hf:
        name = os.path.basename(path).lower()
        if md5(path) not in KNOWN_MD5[name]:
            log('  note: %s is not the version this kit was tested with; carrying on.' % os.path.basename(path))
    progress('check', 1)

    out = os.path.abspath(out)
    work = out + '.work'
    os.makedirs(work, exist_ok=True)
    try:
        unpacked = os.path.join(work, 'unpacked')
        if not os.path.isdir(os.path.join(unpacked, 'diabdat')) or (hf and not os.path.isdir(os.path.join(unpacked, 'hellfire'))):
            log('Unpacking the archives (a few minutes)...')
            shutil.rmtree(unpacked, ignore_errors=True)
            os.makedirs(unpacked)
            # the tool names its output folders after the archives: DIABDAT.MPQ -> diabdat/
            mpqs = os.path.join(work, 'mpq')
            os.makedirs(mpqs, exist_ok=True)
            staged = []
            for path in [diabdat] + hf:
                link = os.path.join(mpqs, os.path.basename(path).lower())
                if not os.path.exists(link):
                    try:
                        os.link(path, link)
                    except OSError:
                        shutil.copyfile(path, link)
                staged.append(link)
            run([unpacker, '--output-dir', unpacked] + staged, log)
            shutil.rmtree(mpqs, ignore_errors=True)
        progress('unpack', 1)

        games = ['diabdat'] + (['hellfire'] if hf else [])
        for g in games:
            if not os.path.isdir(os.path.join(unpacked, g)):
                raise BuildError('the unpacker made no %s folder' % g)

        log('Packing the speech as FLAC (lossless)...')
        speech = speech_paths(game_files)
        tree = dciso.Tree()
        jobs = []
        flac_dir = os.path.join(work, 'flac')
        for g in games:
            root = os.path.join(unpacked, g)
            for folder, _, names in os.walk(root):
                for name in names:
                    src = os.path.join(folder, name)
                    rel = os.path.relpath(src, root).replace('\\', '/')
                    if rel.lower() in speech and name.lower().endswith('.wav'):
                        rel = rel[:-4] + '.flac'
                        dst = os.path.join(flac_dir, g, rel)
                        jobs.append((src, dst))
                    else:
                        tree.add(g + '/' + rel, src)
        done = [0]
        lock = threading.Lock()

        def one(job):
            src, dst = job
            if not os.path.exists(dst) or os.path.getmtime(dst) < os.path.getmtime(src):
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                encode_flac(flac, ffmpeg, src, dst + '.tmp')
                os.replace(dst + '.tmp', dst)
            with lock:
                done[0] += 1
                progress('flac', done[0] / len(jobs))

        with concurrent.futures.ThreadPoolExecutor(max(1, os.cpu_count() or 1)) as pool:
            list(pool.map(one, jobs))
        for _, dst in jobs:
            g, rel = os.path.relpath(dst, flac_dir).replace('\\', '/').split('/', 1)
            tree.add(g + '/' + rel, dst)
        log('  %d speech files.' % len(jobs))

        # the game's own files from the kit (Hellfire's rules only with Hellfire)
        for folder, _, names in os.walk(game_files):
            for name in names:
                src = os.path.join(folder, name)
                rel = os.path.relpath(src, game_files).replace('\\', '/')
                if rel in ('IP.BIN', 'sort.txt') or (rel.startswith('mods/') and not hf):
                    continue
                tree.add(rel, src)

        weights = {'1st_read.bin': 3000000, 'dcindex.bin': 2000000}
        sort = os.path.join(game_files, 'sort.txt')
        if os.path.exists(sort):
            for line in open(sort, encoding='utf-8'):
                if line.strip():
                    path, weight = line.rsplit(None, 1)
                    weights[path.lower()] = int(weight)

        log('Writing the disc...')
        ip_bin = open(os.path.join(game_files, 'IP.BIN'), 'rb').read()
        iso = os.path.join(work, 'disc.iso')
        total_bytes = sum(n.size for n in tree.walk() if not n.is_dir)
        sectors = dciso.build_iso(tree, iso, ip_bin, weights=weights,
                                  progress=lambda b: progress('iso', b / max(1, total_bytes)))
        if sectors > DISC_SECTORS:
            raise BuildError('the disc is too big: %d sectors, %d fit' % (sectors, DISC_SECTORS))
        dccdi.iso_to_cdi(iso, out, progress=lambda d, n: progress('cdi', d / n))
        log('Done: %s (%d MB, %d%% of a CD-R).' % (out, os.path.getsize(out) // 1048576, 100 * sectors // DISC_SECTORS))
    finally:
        if not keep_work:
            shutil.rmtree(work, ignore_errors=True)
    return out


PARTS = [('check', 0.02), ('unpack', 0.35), ('flac', 0.35), ('iso', 0.13), ('cdi', 0.15)]


def gui():
    import queue
    import tkinter as tk
    from tkinter import filedialog, ttk

    win = tk.Tk()
    win.title('DevilutionX Dreamcast Ultimate - disc builder')
    win.resizable(False, False)
    events = queue.Queue()
    game = tk.StringVar(value=guess_game_folder())
    out = tk.StringVar(value=os.path.join(os.path.expanduser('~'), 'Desktop', 'devilutionx-dc.cdi'))
    use_hf = tk.BooleanVar(value=True)
    frame = ttk.Frame(win, padding=12)
    frame.grid()
    ttk.Label(frame, text='Your Diablo folder (with DIABDAT.MPQ):').grid(row=0, column=0, columnspan=2, sticky='w')
    ttk.Entry(frame, textvariable=game, width=60).grid(row=1, column=0, sticky='we')
    ttk.Button(frame, text='Browse...', command=lambda: game.set(filedialog.askdirectory() or game.get())).grid(row=1, column=1, padx=(6, 0))
    ttk.Label(frame, text='Disc image to make:').grid(row=2, column=0, columnspan=2, sticky='w', pady=(10, 0))
    ttk.Entry(frame, textvariable=out, width=60).grid(row=3, column=0, sticky='we')
    ttk.Button(frame, text='Browse...', command=lambda: out.set(filedialog.asksaveasfilename(
        defaultextension='.cdi', filetypes=[('Disc image', '*.cdi')]) or out.get())).grid(row=3, column=1, padx=(6, 0))
    ttk.Checkbutton(frame, text='Include Hellfire (when its archives are there)', variable=use_hf).grid(row=4, column=0, sticky='w', pady=(10, 0))
    bar = ttk.Progressbar(frame, length=440, maximum=1.0)
    bar.grid(row=5, column=0, columnspan=2, sticky='we', pady=(12, 4))
    text = tk.Text(frame, width=66, height=12, state='disabled')
    text.grid(row=6, column=0, columnspan=2)
    button = ttk.Button(frame, text='Build')
    button.grid(row=7, column=0, columnspan=2, pady=(10, 0))

    def worker():
        base = {name: sum(w for n, w in PARTS[:i]) for i, (name, _) in enumerate(PARTS)}
        weight = dict(PARTS)
        try:
            build(game.get(), out.get(), use_hf.get(), log=lambda s: events.put(('log', s)),
                  progress=lambda part, frac: events.put(('bar', base[part] + weight[part] * frac)))
        except BuildError as e:
            events.put(('log', 'Stopped: %s' % e))
        except Exception as e:
            events.put(('log', 'Something went wrong: %r' % e))
        events.put(('end', None))

    def start():
        button.state(['disabled'])
        bar['value'] = 0
        threading.Thread(target=worker, daemon=True).start()

    def pump():
        try:
            while True:
                kind, value = events.get_nowait()
                if kind == 'log':
                    text.configure(state='normal')
                    text.insert('end', value + '\n')
                    text.see('end')
                    text.configure(state='disabled')
                elif kind == 'bar':
                    bar['value'] = value
                else:
                    button.state(['!disabled'])
        except queue.Empty:
            pass
        win.after(100, pump)

    button.configure(command=start)
    pump()
    win.mainloop()


def main():
    if len(sys.argv) == 1:
        try:
            gui()
            return
        except ImportError:
            pass
    ap = argparse.ArgumentParser(description='Make the DevilutionX Dreamcast Ultimate disc image from your own copy of Diablo.')
    ap.add_argument('--game', default=guess_game_folder(), help='folder with DIABDAT.MPQ (and the Hellfire archives)')
    ap.add_argument('--out', default='devilutionx-dc.cdi', help='disc image to write')
    ap.add_argument('--no-hellfire', action='store_true', help='leave Hellfire off the disc')
    ap.add_argument('--keep-work', action='store_true', help='keep the unpacked data beside the image (faster next time)')
    a = ap.parse_args()
    if not a.game:
        ap.error('--game is needed: the folder with DIABDAT.MPQ')
    last = {}

    def progress(part, frac):
        pct = int(frac * 100)
        if last.get(part) != pct and pct % 10 == 0:
            last[part] = pct
            print('  %s %d%%' % (part, pct), flush=True)

    try:
        build(a.game, a.out, not a.no_hellfire, a.keep_work, progress=progress)
    except BuildError as e:
        sys.exit('Stopped: %s' % e)


if __name__ == '__main__':
    main()
