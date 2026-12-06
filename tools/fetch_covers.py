#!/usr/bin/env python3
"""GTA6-FM Album Art Fetcher

Modes:
  Local folder:
    python3 fetch_covers.py /path/to/music
    python3 fetch_covers.py /path/to/music --dry-run
    python3 fetch_covers.py /path/to/music --force

  PS5 (one-shot):
    python3 fetch_covers.py --ps5
    python3 fetch_covers.py --ps5 --force

  PS5 server (watches for in-game trigger):
    python3 fetch_covers.py --serve
    Then press "Fetch Covers" in the GTA6-FM settings menu.

Options:
    --host 10.0.0.196   PS5 IP (default: 10.0.0.196)
    --port 2121         FTP port (default: 2121)
"""
import os
import sys
import re
import json
import time
import ftplib
import urllib.request
import urllib.parse
from pathlib import Path

PS5_HOST = '10.0.0.196'
PS5_PORT = 2121
BASE_DIR = '/data/gta6-fm'
COVERS_DIR = '/data/gta6-fm/covers'
AUDIO_EXTS = {'.mp3', '.flac', '.wav', '.ogg', '.m4a', '.aac', '.wma'}
COVER_NAMES = {'cover.jpg', 'cover.png', 'cover.jpeg', 'folder.jpg', 'folder.png',
               'album.jpg', 'album.png'}
ARTWORK_SIZE = 600
LOCAL_TMP = '/tmp/gta6fm_covers'


def clean_query(text):
    text = re.sub(r'\(.*?\)|\[.*?\]', '', text)
    text = re.sub(r'[⭐️🔥🎵✨]', '', text)
    text = re.sub(r'\b(mp3|flac|320kbps|128kbps|wav|ogg|kbps|pmedia|va|radio|version'
                  r'|remix|edit|feat\.?|from|soundtrack|main|single|album)\b', '', text, flags=re.IGNORECASE)
    text = re.sub(r'\.{2,}', ' ', text)
    text = re.sub(r'_', ' ', text)
    text = re.sub(r'\s+', ' ', text).strip()
    return text


def parse_track_name(filename):
    name = Path(filename).stem
    name = re.sub(r'^\d+[\.\-\s]+', '', name).strip()
    if ' - ' in name:
        parts = name.split(' - ', 1)
        artist = clean_query(parts[0].strip())
        title = clean_query(parts[1].strip())
        return artist, title
    return '', clean_query(name)


def sanitize_cover_name(artist, title):
    name = f"{artist} - {title}" if artist else title
    name = re.sub(r'[/\\:*?"<>|]', '_', name)
    return name[:120]


def search_itunes(query):
    try:
        url = 'https://itunes.apple.com/search?' + urllib.parse.urlencode({
            'term': query, 'media': 'music', 'entity': 'song', 'limit': 1
        })
        req = urllib.request.Request(url, headers={'User-Agent': 'GTA6FM-CoverFetcher/1.0'})
        with urllib.request.urlopen(req, timeout=10) as resp:
            data = json.loads(resp.read())
            if data.get('resultCount', 0) > 0:
                art_url = data['results'][0].get('artworkUrl100', '')
                if art_url:
                    return art_url.replace('100x100', f'{ARTWORK_SIZE}x{ARTWORK_SIZE}')
    except:
        pass
    return None


def search_deezer(query):
    try:
        url = 'https://api.deezer.com/search?' + urllib.parse.urlencode({
            'q': query, 'limit': 1
        })
        req = urllib.request.Request(url, headers={'User-Agent': 'GTA6FM-CoverFetcher/1.0'})
        with urllib.request.urlopen(req, timeout=10) as resp:
            data = json.loads(resp.read())
            if data.get('data') and len(data['data']) > 0:
                album = data['data'][0].get('album', {})
                art_url = album.get('cover_big', '')
                if art_url:
                    return art_url
    except:
        pass
    return None


def download_image(url, dest):
    try:
        req = urllib.request.Request(url, headers={'User-Agent': 'GTA6FM-CoverFetcher/1.0'})
        with urllib.request.urlopen(req, timeout=15) as resp:
            data = resp.read()
            if len(data) > 1000:
                with open(dest, 'wb') as f:
                    f.write(data)
                return True
    except:
        pass
    return False


# ── Local folder mode ──────────────────────────────────────────────

def scan_music_dir(root):
    folders = {}
    for dirpath, _, filenames in os.walk(root):
        tracks = [f for f in filenames if Path(f).suffix.lower() in AUDIO_EXTS]
        if tracks:
            folders[dirpath] = tracks
    return folders


def has_cover(folder):
    for name in COVER_NAMES:
        if os.path.exists(os.path.join(folder, name)):
            return True
    return False


def run_local(music_dir, dry_run=False, force=False, per_track=True):
    print(f"Scanning: {music_dir}")
    folders = scan_music_dir(music_dir)
    print(f"Found {len(folders)} folders with audio files\n")

    fetched = skipped = failed = 0
    os.makedirs(LOCAL_TMP, exist_ok=True)

    for folder, tracks in sorted(folders.items()):
        rel = os.path.relpath(folder, music_dir)

        if per_track:
            for t in tracks:
                artist, title = parse_track_name(t)
                if not artist and not title:
                    continue
                cover_name = sanitize_cover_name(artist, title) + '.jpg'
                cover_path = os.path.join(folder, 'covers', cover_name)
                if os.path.exists(cover_path) and not force:
                    skipped += 1
                    continue

                query = f"{artist} {title}".strip()
                print(f"  [{rel}] {artist} - {title}", end=' ... ')
                if dry_run:
                    print("(dry run)")
                    continue

                art_url = search_itunes(query)
                source = 'iTunes'
                if not art_url:
                    art_url = search_deezer(query)
                    source = 'Deezer'

                if art_url:
                    os.makedirs(os.path.join(folder, 'covers'), exist_ok=True)
                    if download_image(art_url, cover_path):
                        sz = os.path.getsize(cover_path) / 1024
                        print(f"OK ({source}, {sz:.0f} KB)")
                        fetched += 1
                    else:
                        print("download failed")
                        failed += 1
                else:
                    print("not found")
                    failed += 1
                time.sleep(0.3)
        else:
            if has_cover(folder) and not force:
                skipped += 1
                continue
            artist, title = '', ''
            for t in tracks:
                a, ti = parse_track_name(t)
                if a and ti:
                    artist, title = a, ti
                    break
                if not artist and a: artist = a
                if not title and ti: title = ti
            query = f"{artist} {title}".strip()
            if not query:
                query = clean_query(Path(folder).name)
            print(f"[{rel}] Searching: \"{query}\"", end=' ... ')
            if dry_run:
                print("(dry run)")
                continue
            art_url = search_itunes(query)
            source = 'iTunes'
            if not art_url:
                art_url = search_deezer(query)
                source = 'Deezer'
            if art_url:
                dest = os.path.join(folder, 'cover.jpg')
                if download_image(art_url, dest):
                    sz = os.path.getsize(dest) / 1024
                    print(f"OK ({source}, {sz:.0f} KB)")
                    fetched += 1
                else:
                    print("download failed")
                    failed += 1
            else:
                print("not found")
                failed += 1
            time.sleep(0.5)

    print(f"\nDone! Fetched: {fetched} | Skipped: {skipped} | Not found: {failed}")


# ── PS5 FTP mode ──────────────────────────────────────────────────

def ftp_connect(host, port):
    ftp = ftplib.FTP()
    ftp.connect(host, port, timeout=10)
    ftp.login()
    return ftp


def ftp_mkdir(ftp, path):
    try:
        ftp.mkd(path)
    except ftplib.error_perm:
        pass


def ftp_list_dir(ftp, path):
    try:
        ftp.cwd(path)
        entries = []
        ftp.retrlines('NLST', entries.append)
        return [e for e in entries if e not in ('.', '..')]
    except:
        return []


def ftp_file_exists(ftp, path):
    try:
        ftp.size(path)
        return True
    except:
        return False


def run_ps5(host, port, force=False):
    os.makedirs(LOCAL_TMP, exist_ok=True)

    print(f"Connecting to PS5 at {host}:{port}...")
    ftp = ftp_connect(host, port)
    print("Connected!\n")

    # Ensure covers directory exists
    ftp_mkdir(ftp, COVERS_DIR)

    # List existing covers
    existing_covers = set()
    if not force:
        existing_covers = set(c.lower() for c in ftp_list_dir(ftp, COVERS_DIR))

    # List music directories
    base_entries = []
    ftp.cwd(BASE_DIR)
    ftp.retrlines('LIST', base_entries.append)

    music_dirs = []
    for line in base_entries:
        parts = line.split(None, 8)
        if len(parts) < 9:
            continue
        if line.startswith('d') and parts[-1] not in ('.', '..', 'themes', 'icons', 'covers'):
            music_dirs.append(parts[-1])

    print(f"Found {len(music_dirs)} music folders\n")

    fetched = skipped = failed = total = 0

    for mdir in sorted(music_dirs):
        ftp_path = f"{BASE_DIR}/{mdir}"
        files = ftp_list_dir(ftp, ftp_path)
        audio_files = [f for f in files if Path(f).suffix.lower() in AUDIO_EXTS]

        if not audio_files:
            continue

        print(f"[{mdir}] {len(audio_files)} tracks")

        for track in audio_files:
            total += 1
            artist, title = parse_track_name(track)
            if not artist and not title:
                continue

            cover_name = sanitize_cover_name(artist, title) + '.jpg'

            if cover_name.lower() in existing_covers and not force:
                skipped += 1
                continue

            query = f"{artist} {title}".strip()
            print(f"  {artist} - {title}", end=' ... ')

            art_url = search_itunes(query)
            source = 'iTunes'
            if not art_url:
                art_url = search_deezer(query)
                source = 'Deezer'

            if art_url:
                local_file = os.path.join(LOCAL_TMP, cover_name)
                if download_image(art_url, local_file):
                    try:
                        ftp.cwd(COVERS_DIR)
                        with open(local_file, 'rb') as f:
                            ftp.storbinary(f'STOR {cover_name}', f)
                        sz = os.path.getsize(local_file) / 1024
                        print(f"OK ({source}, {sz:.0f} KB)")
                        existing_covers.add(cover_name.lower())
                        fetched += 1
                    except Exception as e:
                        print(f"upload failed: {e}")
                        failed += 1
                    os.remove(local_file)
                else:
                    print("download failed")
                    failed += 1
            else:
                print("not found")
                failed += 1

            time.sleep(0.3)

    # Write status back so PS5 knows we're done
    try:
        ftp.cwd(BASE_DIR)
        from io import BytesIO
        status = f"done {fetched} fetched {skipped} skipped {failed} failed\n".encode()
        ftp.storbinary('STOR fetch_status.txt', BytesIO(status))
    except:
        pass

    ftp.quit()
    print(f"\nDone! Total tracks: {total} | Fetched: {fetched} | Skipped: {skipped} | Not found: {failed}")


# ── Server mode (watches for PS5 trigger) ─────────────────────────

def run_serve(host, port):
    print(f"GTA6-FM Cover Art Server")
    print(f"Watching PS5 at {host}:{port} for fetch requests...")
    print(f"Press Ctrl+C to stop.\n")

    while True:
        try:
            ftp = ftp_connect(host, port)
            trigger_path = f"{BASE_DIR}/fetch_request.txt"

            if ftp_file_exists(ftp, trigger_path):
                print(f"\n[{time.strftime('%H:%M:%S')}] Fetch request detected! Starting...\n")
                # Delete trigger
                try:
                    ftp.delete(trigger_path)
                except:
                    pass
                ftp.quit()

                # Run the full fetch
                run_ps5(host, port, force=False)
                print(f"\n[{time.strftime('%H:%M:%S')}] Waiting for next request...\n")
            else:
                ftp.quit()
        except Exception as e:
            pass

        time.sleep(5)


# ── Main ──────────────────────────────────────────────────────────

def main():
    args = sys.argv[1:]
    host = PS5_HOST
    port = PS5_PORT
    force = '--force' in args
    dry_run = '--dry-run' in args

    if '--host' in args:
        idx = args.index('--host')
        host = args[idx + 1]
    if '--port' in args:
        idx = args.index('--port')
        port = int(args[idx + 1])

    if '--serve' in args:
        run_serve(host, port)
    elif '--ps5' in args:
        run_ps5(host, port, force)
    elif len(args) >= 1 and not args[0].startswith('-'):
        music_dir = args[0]
        if not os.path.isdir(music_dir):
            print(f"Error: {music_dir} is not a directory")
            sys.exit(1)
        per_track = '--per-track' in args
        run_local(music_dir, dry_run, force, per_track)
    else:
        print(__doc__)
        sys.exit(1)


if __name__ == '__main__':
    main()
