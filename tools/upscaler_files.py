"""The upscaler DLLs of NVIDIA, AMD and Intel, downloaded beside the game once the player accepted the maker's licence
(the launcher's Upscaler files screen asks for that).

    toolchain/python/python.exe tools/upscaler_files.py nvidia|amd|intel <folder of tacticbunnies.exe>
    toolchain/python/python.exe tools/upscaler_files.py test

Each file comes from the maker's own GitHub repository at a pinned commit and is checked against its SHA-256 before it
takes the place of the old one; the pins are those of Witch Time's wtbuild. A file that is there already is kept.
"""
import hashlib
import sys
import tempfile
import urllib.request
from pathlib import Path

# vendor: (download folder, {path there: (name beside the game, sha256)})
VENDORS = {
    'nvidia': ('https://github.com/NVIDIA/DLSS/raw/9981c6350dc58c0ce21f024fd65e31e851c31689/', {   # SDK 310.9.16
        'LICENSE.txt': ('LICENSE-NVIDIA-RTX-SDKS.txt', 'd4216e39ebef5f9b50a6712ebb37beeb5379862a67733a9999c651f21592aaf0'),
        'lib/Windows_x86_64/rel/nvngx_dlss.dll':
            ('nvngx_dlss.dll', 'd00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e'),
        'lib/Windows_x86_64/rel/nvngx_dlssg.dll':
            ('nvngx_dlssg.dll', '8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7')}),
    'amd': ('https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/raw/7539ae8b6568ad29ed78a753404351daf3b5cca7/'
            'Kits/FidelityFX/', {   # SDK 2.4.0 (FSR 4.1.2)
        'docs/license.md': ('LICENSE-AMD-FSR-SDK.md', '32357259b965d6a8001e9e508ba60eda6034027c5923a7d226ffbaff813c2bfb'),
        'signedbin/amd_fidelityfx_loader_vk.dll':
            ('amd_fidelityfx_loader_vk.dll', '38a56a01fb3565c0757d9f5c1e4e69de4b65e5f2e5769b323b200dc1f142bab9'),
        'signedbin/amd_fidelityfx_upscaler_vk.dll':
            ('amd_fidelityfx_upscaler_vk.dll', '4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7')}),
    'intel': ('https://github.com/intel/xess/raw/8fe81bdbbaf00b3c1b733fd0d830c333dc84e6f0/', {   # SDK 3.0.2
        'LICENSE.txt': ('LICENSE-INTEL-XESS-SDK.txt', '784be42c39a4a4d03cf85d88e15e59d75828fca773ce45b8dbfffbd7eaf208df'),
        'bin/libxess.dll': ('libxess.dll', '251659dd84a3e84de67c886a4186e01f3eca49b00641906fe38bb6b807e5d5b7')}),
}


def sha256(path):
    with open(path, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def get(base, files, dest):
    for member, (name, want) in files.items():
        path, part = dest / name, dest / (name + '.part')
        if path.is_file() and sha256(path) == want:
            print(f'{name}: already there', flush=True)
            continue
        try:
            with urllib.request.urlopen(base + member, timeout=60) as r, open(part, 'wb') as f:
                total, done = int(r.headers.get('Content-Length') or 0), 0
                while block := r.read(1 << 20):
                    f.write(block)
                    done += len(block)
                    print(f'{name}: {done >> 10} of {max(total, done) >> 10} KB', flush=True)
            if (got := sha256(part)) != want:
                sys.exit(f'{name}: not the expected file (SHA-256 {got}), nothing was changed')
            part.replace(path)
        except PermissionError:
            sys.exit(f'{name}: in use. Close the game, then try again.')
        except OSError as e:
            sys.exit(f'{name}: download failed: {e}')
        finally:
            part.unlink(missing_ok=True)


def test():
    with tempfile.TemporaryDirectory() as t:
        src, dest = Path(t, 'src'), Path(t, 'dest')
        src.mkdir(), dest.mkdir()
        (src / 'a').write_bytes(b'new')
        (dest / 'a.dll').write_bytes(b'old')
        base = src.as_uri() + '/'
        try:
            get(base, {'a': ('a.dll', '0' * 64)}, dest)
        except SystemExit:
            assert (dest / 'a.dll').read_bytes() == b'old' and not (dest / 'a.dll.part').exists()
        else:
            raise AssertionError('a wrong file was taken')
        get(base, {'a': ('a.dll', hashlib.sha256(b'new').hexdigest())}, dest)
        assert (dest / 'a.dll').read_bytes() == b'new'
    print('test: ok')


if __name__ == '__main__':
    if sys.argv[1:] == ['test']:
        test()
    elif len(sys.argv) == 3 and sys.argv[1] in VENDORS and Path(sys.argv[2]).is_dir():
        get(*VENDORS[sys.argv[1]], Path(sys.argv[2]))
    else:
        sys.exit(__doc__)
