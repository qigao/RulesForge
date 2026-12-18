"""Restore explicitly selected published SDKs for the Slate build."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import tempfile


def run(*args):
    return subprocess.check_output(list(map(str, args)), text=True).strip()


def version(name):
    value = os.environ[name]
    if not re.fullmatch(r'\d+\.\d+\.\d+(?:-[0-9A-Za-z.]+)?', value):
        raise ValueError(f'{name} must be an exact release version without v')
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rid', required=True, choices=PROFILES)
    parser.add_argument('--host-rid', choices=HOST_RIDS)
    parser.add_argument('--profile', choices=SDK_PROFILES)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    profile = args.profile or PROFILES[args.rid][0]
    if SDK_PROFILES[profile][0] != args.rid:
        raise ValueError('The SDK profile must match the target RID')
    triplet = SDK_PROFILES[profile][1]
    host_rid = args.host_rid or args.rid
    if host_rid not in HOST_RIDS:
        raise ValueError('Cross builds require --host-rid for the generator host')
    versions = {repo: version(key) for repo, key in VERSIONS.items()}
    slate_version = version('SLATE_VERSION')
    infra = Path(os.environ['VCPKG_CACHE_REPOSITORY_ROOT']).resolve()
    if run('git', '-C', infra, 'rev-parse', 'HEAD') != run(
            'git', '-C', infra, 'rev-parse', 'v' + versions['vcpkg-cache'] + '^{commit}'):
        raise ValueError('The infrastructure checkout must match VCPKG_CACHE_VERSION')
    if run('git', '-C', infra, 'status', '--porcelain'):
        raise ValueError('The selected infrastructure checkout has local changes')
    spec = importlib.util.spec_from_file_location(
        'archive_transport', infra / 'scripts/setup-compiler-toolchain.py')
    transport = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(transport)
    destination = root / 'build/dependencies'
    archives = destination / 'archives'
    archives.mkdir(parents=True, exist_ok=True)
    environment = {key: versions[repo] for repo, key in VERSIONS.items()}
    environment.update(VCPKG_TARGET_TRIPLET=triplet,
                       VCPKG_CACHE_REPOSITORY_ROOT=infra.as_posix())
    if args.rid == 'android-arm64-v8a':
        environment['ANDROID_ABI'] = 'arm64-v8a'
    releases = {}

    def release(repo):
        if repo not in releases:
            selected = json.loads(run('gh', 'api',
                f'repos/qigao/{repo}/releases/tags/v{versions[repo]}'))
            if (selected['draft'] or selected['prerelease']
                    or selected['tag_name'] != 'v' + versions[repo]):
                raise ValueError('Expected an exact published release: ' + repo)
            releases[repo] = selected
        return releases[repo]

    def asset(repo, name):
        items = [a for a in release(repo)['assets'] if a['name'] == name]
        if len(items) != 1 or not re.fullmatch(r'sha256:[0-9a-f]{64}', items[0].get('digest', '')):
            raise ValueError(f'Missing unique SHA-256-qualified asset: {repo}/{name}')
        return items[0]

    def download(repo, name, *, cache_name=None):
        item = asset(repo, name)
        archive = archives / (cache_name or name)
        if not archive.exists():
            transport.verified_download(item['browser_download_url'], archive,
                                        item['digest'][7:], transport.MAX_ARCHIVE)
        with archive.open('rb') as stream:
            digest = hashlib.file_digest(stream, 'sha256').hexdigest()
        if digest != item['digest'][7:] or archive.stat().st_size != item['size']:
            raise ValueError('Release archive size/digest mismatch: ' + name)
        return archive, item

    def sdk(repo, prefix, required_file, selected_profile, *, archive_name=None, payload='.',
            selected_triplet=triplet):
        name = archive_name or f'{repo}-{versions[repo]}-{selected_profile}.tar'
        if repo == 'salts-base':
            metadata, _ = download(repo, f'{repo}-{versions[repo]}-manifest.json')
            manifest = json.loads(metadata.read_text(encoding='utf-8-sig'))
            producer, = [s for s in manifest['sdks'] if s['platform'] == selected_profile]
            item = asset(repo, name)
            if (manifest['schemaVersion'] != 1 or manifest['name'] != 'SaltsBase'
                    or manifest['repository'] != 'https://github.com/qigao/salts-base'
                    or manifest['version'] != versions[repo]
                    or manifest['tag'] != release(repo)['tag_name']
                    or manifest['dependencies']['release'] != 'v' + versions['vcpkg-cache']
                    or manifest['ci']['conclusion'] != 'success'
                    or not manifest['ci']['runId'] or producer['file'] != name
                    or producer['triplet'] != selected_triplet
                    or producer['sizeBytes'] != item['size']
                    or 'sha256:' + producer['sha256'] != item['digest']):
                raise ValueError('SaltsBase manifest does not qualify the selected SDK')
        elif repo == 'cmeta':
            metadata, _ = download(repo, f'{repo}-{versions[repo]}-manifest.json')
            manifest = json.loads(metadata.read_text(encoding='utf-8-sig'))
            producer, = [s for s in manifest['sdks'] if s['platform'] == selected_profile]
            item = asset(repo, name)
            if (manifest['schemaVersion'] != 1 or manifest['name'] != 'CMeta'
                    or manifest['version'] != versions[repo]
                    or manifest['tag'] != release(repo)['tag_name']
                    or manifest['repository'] != 'https://github.com/qigao/cmeta'
                    or manifest['ci']['conclusion'] != 'success'
                    or producer['file'] != name or producer['sizeBytes'] != item['size']
                    or 'sha256:' + producer['sha256'] != item['digest']
                    or manifest['dependencies']['vcpkg-cache'] != versions['vcpkg-cache']):
                raise ValueError('CMeta manifest does not qualify the selected SDK')
            required_base = manifest['dependencies']['SaltsBase']
            if required_base != versions['salts-base']:
                raise ValueError(f'CMeta {versions[repo]} release requires SaltsBase '
                                 f'{required_base}; selected {versions["salts-base"]}. '
                                 'A matching published CMeta SDK is required.')
        elif repo in SLATE_SDK_DEPENDENCIES:
            metadata, _ = download(repo, f'{repo}-{versions[repo]}-manifest.json')
            manifest = json.loads(metadata.read_text(encoding='utf-8-sig'))
            producer, = [s for s in manifest['sdks'] if s['profile'] == selected_profile]
            item = asset(repo, name)
            # TODO(P2-upstream-sync): Restore exact CMeta/SaltsUtils equality for chttp/turbodb
            # once downstream releases matching CMeta 0.1.18 + SaltsUtils 0.1.19 are published.
            required_deps = SLATE_SDK_DEPENDENCIES[repo]
            if (manifest['schema'] != 1 or manifest['version'] != versions[repo]
                    or manifest['tag'] != release(repo)['tag_name']
                    or producer['file'] != name or producer['sizeBytes'] != item['size']
                    or 'sha256:' + producer['sha256'] != item['digest']
                    or any(manifest['dependencies'][key] != versions[dependency]
                           for key, dependency in required_deps)):
                raise ValueError(f'{repo} manifest does not qualify the selected SDK/dependency set')
        elif repo == 'turbowasm':
            metadata, _ = download(repo, 'release-manifest.json',
                                   cache_name=f'turbowasm-{versions[repo]}-manifest.json')
            manifest = json.loads(metadata.read_text(encoding='utf-8-sig'))
            producer, = [s for s in manifest['sdks'] if s['profile'] == selected_profile]
            item = asset(repo, name)
            # TODO(P2-upstream-sync): Restore exact dependency equality for turbowasm
            # once a TurboWasm release matching CMeta 0.1.18 + SaltsUtils 0.1.19 is published.
            if (manifest['schema'] != 1 or manifest['repository'] != 'qigao/turbowasm'
                    or manifest['version'] != versions[repo]
                    or manifest['tag'] != release(repo)['tag_name']
                    or manifest['slate_version'] != slate_version
                    or manifest['cache_version'] != versions['vcpkg-cache']
                    or manifest['dependencies']['salts-base'] != versions['salts-base']
                    or producer['dependencies'] != manifest['dependencies']
                    or producer['cache_version'] != manifest['cache_version']
                    or producer['version'] != manifest['version']
                    or producer['source'] != manifest['commit']
                    or producer['producer_run'] != manifest['producer_run']
                    or producer['triplet'] != selected_triplet
                    or producer['file'] != name or producer['sizeBytes'] != item['size']
                    or 'sha256:' + producer['sha256'] != item['digest']):
                raise ValueError('TurboWasm manifest does not qualify the selected SDK/dependency set')
            ci = json.loads(run('gh', 'api', f'repos/qigao/{repo}/actions/runs/{producer["producer_run"]}'))
            if (ci['conclusion'] != 'success' or ci['head_sha'] != producer['source']
                    or ci['run_attempt'] != producer['run_attempt']):
                raise ValueError('TurboWasm producer CI does not qualify the selected SDK')
        archive, item = download(repo, name)
        target = destination / f'{repo}-{versions[repo]}-{selected_profile}'
        receipt = dict(repository=repo, version=versions[repo], profile=selected_profile,
                       sha256=item['digest'][7:])
        if target.exists():
            if json.loads((target / 'receipt.json').read_text()) != receipt:
                raise ValueError('SDK receipt mismatch; choose a fresh destination: ' + str(target))
        else:
            with tempfile.TemporaryDirectory(dir=destination) as temporary:
                staging = Path(temporary) / 'sdk'
                if archive.suffix == '.zip':
                    transport.safe_extract(archive, staging)
                else:
                    staging.mkdir()
                    with tarfile.open(archive) as package:
                        package.extractall(staging, filter='data')
                selected_root = staging / payload
                (selected_root / 'receipt.json').write_text(json.dumps(receipt) + '\n')
                selected_root.rename(target)
        if not (target / required_file).is_file():
            raise ValueError('Incomplete SDK: ' + str(target / required_file))
        if repo == 'TurboScript':
            manifest = json.loads((target / 'toad-sdk-manifest.json').read_text(encoding='utf-8-sig'))
            producer = json.loads(run('gh', 'api',
                f'repos/qigao/{repo}/actions/runs/{manifest["producer_run"]}'))
            # TODO(P2-upstream-sync): Restore exact CMeta/SaltsUtils/CNet/CHttp equality for TurboScript
            # once a Toad release matching CMeta 0.1.18 + SaltsUtils 0.1.19 is published.
            if (manifest['schema'] != 1 or manifest['version'] != versions[repo]
                    or manifest['profile'] != selected_profile or manifest['rid'] != args.rid
                    or producer['conclusion'] != 'success'
                    or producer['head_sha'] != manifest['commit']
                    or any(manifest['dependencies'][key] != versions[dependency]
                           for key, dependency in (
                               ('SaltsBase', 'salts-base'),
                               ('vcpkg_cache', 'vcpkg-cache')))):
                raise ValueError('Toad manifest does not qualify the selected SDK/dependency set')
        environment[prefix + '_ROOT'] = target.as_posix()
        print(f'Restored {repo} {versions[repo]} ({selected_profile})', file=sys.stderr)

    sdk('salts-base', 'SALTS_BASE', 'share/slate/salts/pkg.json', profile)
    sdk('cmeta', 'CMETA', 'share/slate/cmeta_cmeta/pkg.json', profile)
    sdk('salts-utils', 'SALTS_UTILS', 'share/slate/data_bind/pkg.json', profile)
    cnet_profile = {'windows-llvm-mingw-x64': 'windows-x64',
                    'linux-clang-x64': 'linux-x64', 'linux-clang-arm64': 'linux-arm64',
                    'macos-clang-arm64': 'macos-arm64'}.get(profile, profile)
    sdk('salts-cnet', 'SALTS_CORE', 'share/slate/cnet/pkg.json', cnet_profile)
    sdk('TurboScript', 'TOAD', 'share/Toad/module.json', profile,
        archive_name=f'toad-{versions["TurboScript"]}-{profile}.tar.gz', payload=args.rid)
    sdk('chttp', 'CHTTP', 'share/slate/chttp_app/pkg.json', profile)
    sdk('turbodb', 'TURBODB', 'share/slate/turbo_orm/pkg.json', profile)
    sdk('turbowasm', 'TURBOWASM', 'share/slate/turbowasm/pkg.json', profile,
        archive_name=f'TurboWasm-{versions["turbowasm"]}-{profile}.zip')
    if host_rid != args.rid:
        host_profile, host_triplet = PROFILES[host_rid]
        sdk('salts-base', 'SALTS_BASE_HOST', 'share/slate/salts/pkg.json',
            host_profile, selected_triplet=host_triplet)
        sdk('cmeta', 'CMETA_HOST', 'share/slate/cmeta_cmeta/pkg.json', host_profile)
        sdk('salts-utils', 'SALTS_UTILS_HOST', 'bin/salts-idlc.exe'
            if host_rid.startswith('windows') else 'bin/salts-idlc', host_profile)
    else:
        for prefix in ('SALTS_BASE', 'CMETA', 'SALTS_UTILS'):
            environment[prefix + '_HOST_ROOT'] = environment[prefix + '_ROOT']
    helper = infra / 'scripts/restore-native-dependency.py'
    os.environ['VCPKG_TARGET_TRIPLET'] = triplet
    lock = destination / f'vcpkg-cache-{triplet}.lock.json'
    run(sys.executable, helper, 'resolve-release', root / f'slates/dependencies/{triplet}.lock.json',
        '--output-lock', lock)
    receipt = json.loads(run(sys.executable, helper, 'locked', lock,
        '--destination', destination / f'vcpkg-cache-{versions["vcpkg-cache"]}-{triplet}',
        '--payload', 'vcpkg_installed', '--require', f'{triplet}/include/zstd.h', '--reuse'))
    environment['VCPKG_INSTALLED_DIR'] = receipt['root']

    def package(repo, package_id, selected_version, payload, required, prefix, executable=False):
        name = f'{package_id}.{selected_version}.nupkg'
        archive, item = download(repo, name)
        lock = destination / (name + '.lock.json')
        lock.write_text(json.dumps({'schema': 1, 'sha256': item['digest'][7:], 'source': {
            'kind': 'package', 'feed': 'https://nuget.pkg.github.com/qigao/index.json',
            'id': package_id, 'version': selected_version}}) + '\n')
        command = [sys.executable, helper, 'locked', lock, '--archive', archive,
            '--destination', destination / f'{package_id}-{selected_version}-{payload.replace("/", "-")}',
            '--payload', payload, '--require', required, '--reuse']
        if executable:
            command += ['--executable', required]
        receipt = json.loads(run(*command))
        environment[prefix] = receipt['root']

    package('vcpkg-cache', 'Qigao.Re2c.Binary', '4.6.7', 'tools/' + host_rid,
            'bin/re2c.exe' if host_rid.startswith('windows') else 'bin/re2c', 'RE2C_ROOT', True)
    package('vcpkg-cache', 'Qigao.Lemon.Binary', '1.0.0', 'tools/' + host_rid,
            'bin/lemon.exe' if host_rid.startswith('windows') else 'bin/lemon', 'LEMON_ROOT', True)
    output = root / 'build/native-sdk-environment.json'
    output.write_text(json.dumps(environment, indent=2) + '\n')
    print(json.dumps(environment))


VERSIONS = {'vcpkg-cache': 'VCPKG_CACHE_VERSION', 'salts-base': 'SALTS_BASE_VERSION',
            'cmeta': 'CMETA_VERSION', 'salts-utils': 'SALTS_UTILS_VERSION',
            'salts-cnet': 'SALTS_CORE_VERSION', 'TurboScript': 'TOAD_VERSION',
            'chttp': 'CHTTP_VERSION', 'turbodb': 'TURBODB_VERSION',
            'turbowasm': 'TURBOWASM_VERSION'}
SLATE_SDK_DEPS = (('SaltsBase', 'salts-base'), ('CMeta', 'cmeta'),
                  ('vcpkg-cache', 'vcpkg-cache'))
# TODO(P2-upstream-sync): Restore CMeta/SaltsUtils strict match for chttp/turbodb after their 0.1.18/0.1.19 release.
SLATE_SDK_DOWNSTREAM_DEPS = (('SaltsBase', 'salts-base'), ('vcpkg-cache', 'vcpkg-cache'),
                             ('SaltsCNet', 'salts-cnet'))
SLATE_SDK_DEPENDENCIES = {'salts-utils': SLATE_SDK_DEPS, 'chttp': SLATE_SDK_DOWNSTREAM_DEPS,
                          'turbodb': SLATE_SDK_DOWNSTREAM_DEPS}
TURBOWASM_DEPENDENCIES = ('chttp', 'cmeta', 'salts-base', 'salts-cnet', 'salts-utils', 'turbodb')
PROFILES = {'windows-x64': ('windows-llvm-mingw-x64', 'qigao-x64-windows-llvm-mingw'),
            'linux-x64': ('linux-clang-x64', 'x64-linux'),
            'linux-arm64': ('linux-clang-arm64', 'arm64-linux'),
            'macos-arm64': ('macos-clang-arm64', 'arm64-osx'),
            'android-arm64-v8a': ('android-arm64', 'arm64-android')}
HOST_RIDS = ('windows-x64', 'linux-x64', 'linux-arm64', 'macos-arm64')
SDK_PROFILES = {profile: (rid, triplet) for rid, (profile, triplet) in PROFILES.items()}
SDK_PROFILES.update({'windows-msvc-x64': ('windows-x64', 'x64-windows'),
                     'linux-gcc-x64': ('linux-x64', 'x64-linux')})

if __name__ == '__main__':
    main()
