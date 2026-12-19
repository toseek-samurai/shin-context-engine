#!/usr/bin/env python3
"""Stage the ARM64 Sequoia OpenSSL bottle outside the installed Homebrew tree."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


def stage(destination):
    if os.uname().sysname != 'Darwin' or os.uname().machine != 'arm64':
        raise SystemExit('The native preview requires an Apple Silicon build host.')
    destination = destination.absolute()
    destination.parent.mkdir(parents=True, exist_ok=True)
    if os.path.lexists(destination):
        raise SystemExit(f'Choose a new empty destination. Already present: {destination}')
    with tempfile.TemporaryDirectory(dir=destination.parent, prefix='shin-crypto-') as tmp:
        work = Path(tmp)
        cache = work / 'cache'
        # Homebrew checks the download against its own formula metadata. Never
        # install, unlink, or change a package in the developer's prefix.
        env = dict(os.environ, HOMEBREW_CACHE=str(cache), HOMEBREW_NO_AUTO_UPDATE='1',
                   HOMEBREW_NO_ANALYTICS='1', HOMEBREW_NO_ENV_HINTS='1', HOMEBREW_NO_ENV_FILE='1')
        env.pop('HOMEBREW_NO_INSTALL_FROM_API', None)
        subprocess.run(['brew', 'fetch', '--os=sequoia', '--arch=arm', '--formula', 'openssl@3'],
                       check=True, env=env)
        bottles = list((cache / 'downloads').glob('*--openssl@3--*.arm64_sequoia.bottle*.tar.gz'))
        if len(bottles) != 1 or bottles[0].is_symlink():
            raise SystemExit('Expected one verified Homebrew OpenSSL 3 bottle for arm64_sequoia.')
        unpacked = work / 'unpacked'
        unpacked.mkdir()
        subprocess.run(['/usr/bin/tar', '-xf', bottles[0], '-C', unpacked], check=True)
        prefixes = list((unpacked / 'openssl@3').glob('3.*'))
        if len(prefixes) != 1 or not prefixes[0].is_dir() or prefixes[0].is_symlink():
            raise SystemExit('Unexpected OpenSSL bottle layout.')
        prefix = prefixes[0]
        library = prefix / 'lib/libcrypto.3.dylib'
        if (library.is_symlink() or not library.is_file() or not library.resolve().is_relative_to(prefix)
                or (prefix / 'lib/libcrypto.dylib').resolve() != library):
            raise SystemExit('Expected a private libcrypto.3.dylib in the extracted bottle.')
        info = subprocess.check_output(['/usr/bin/vtool', '-show-build', library], text=True)
        versions = re.findall(r'\bminos (\d+)\.(\d+)(?:\.(\d+))?', info)
        if not versions or any(tuple(int(n or 0) for n in v) > (15, 0, 0) for v in versions):
            raise SystemExit('The selected OpenSSL bottle does not support macOS 15.0.')
        # The unpoured bottle has a placeholder install name. Use the eventual
        # absolute location until CPack relocates both copies inside the kit.
        subprocess.run(['/usr/bin/install_name_tool', '-id', destination / 'lib/libcrypto.3.dylib', library],
                       check=True)
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', library], check=True)
        subprocess.run(['/usr/bin/codesign', '--verify', '--strict', library], check=True)
        prefix.rename(destination)
    print(f'OpenSSL development prefix for the macOS 15 kit: {destination}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('destination', type=Path)
    stage(parser.parse_args().destination)
