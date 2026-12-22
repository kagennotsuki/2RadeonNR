"""Freeze a trusted 0.1.1 build, or compare a staged bundle to its manifest without loading DLLs."""
import argparse
import hashlib
import json
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('root', type=Path, help='directory containing dlssnr_core.dll and dlssnr-amd/')
parser.add_argument('manifest', type=Path)
parser.add_argument('--worker-direct', action='store_true', help='require stage 2 DX12 binding and Vulkan isolation')
parser.add_argument('--host', type=Path, help='separate ASI and DLL build directory')
parser.add_argument('--worker', type=Path, help='separate Vulkan worker build directory')
parser.add_argument('--record', type=Path, metavar='OFFICIAL_PACKAGE',
                    help='create a new manifest after verifying original package assets')
args = parser.parse_args()
root = args.root
data = root / 'dlssnr-amd'
files = {'dlssnr_core.dll': root, '2radeonnr.asi': args.host or root,
         '2radeonnr.dll': args.host or root, '2radeonnr_vulkan_worker.dll': args.worker or root}
markers = ('ProcessingSize011', 'HdrSize011', 'SetProcessingV1', 'SetHdrV1', 'ProducedOutputV1', 'GetStatusV1')
result = {}
for name, folder in files.items():
    binary = (folder / name).read_bytes()
    if args.worker_direct:
        for marker in (b'TwoRadeonNrBindWorker011\0', b'TwoRadeonNrSubmitted011\0'):
            if (marker in binary) != (name != '2radeonnr_vulkan_worker.dll'):
                raise SystemExit(f'{name}: incorrect Direct worker interface {marker!r}')
    for key in markers:
        if ('TwoRadeonNr' + key + '\0').encode() not in binary:
            raise SystemExit(f'{name}: missing 011 interface marker {key}')
    result[name] = hashlib.sha256(binary).hexdigest()

def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()

def check(path, expected):
    if not path.is_file() or digest(path) != expected:
        raise SystemExit(f'Missing or modified: {path}')

if args.record:
    original = args.record / 'dlssnr-amd'
    for arch in ('rdna3', 'rdna4'):
        if args.worker_direct and not (original / 'aco' / arch / 'd3d12_outer.nra').is_file():
            raise SystemExit(f'Missing outer ACO archive: {arch}')
        if not (original / 'aco' / arch / 'records').is_dir():
            raise SystemExit(f'Missing package records: {arch}')
    for src in original.rglob('*'):
        if src.is_file():
            check(data / src.relative_to(original), digest(src))
    if len(list(data.glob('*.bin'))) < 7:
        raise SystemExit('Incomplete weights')
    for path in sorted(data.rglob('*')):
        # Driver-generated caches vary by GPU and change during normal inference.
        if path.is_file() and path.name != 'pipeline.cache' and 'aco-cache' not in path.parts:
            result[path.relative_to(root).as_posix()] = digest(path)
    with args.manifest.open('x', encoding='utf8') as stream:
        json.dump(result, stream, indent=2)
else:
    expected = json.loads(args.manifest.read_text(encoding='utf8'))
    for key, value in result.items():
        if expected.get(key) != value:
            raise SystemExit(f'Wrong build: {key}')
    resources = {k: v for k, v in expected.items() if k.startswith('dlssnr-amd/')}
    if not resources:
        raise SystemExit('No resources in manifest')
    for key, value in resources.items():
        check(root / key, value)
    result.update(resources)
print(f'011: {len(result)} files OK')

