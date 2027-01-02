"""Run paired 2K diagnostic captures without modifying the installed cooked sample."""
from pathlib import Path
import hashlib
import json
import os
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
TREE = ROOT / 'build/win_x64_release'
HOME = ROOT / 'build/G27'
FIXTURE = ROOT / 'build/win_x64_gfx24_hardware_rt_release/Tests/Fixtures/ProbeVisibility/room.bin'
SEEDS = (2603, 9457, 17389, 42131)


def digest(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def save(path, data):
    with path.open('x', encoding='utf8') as handle:
        json.dump(data, handle, indent=2)


def run(host_tag, cook_tag, label, seed, pulse, apply, partition=0, series=0):
    assert __debug__ and Path.cwd() == ROOT
    assert all(re.fullmatch('[a-z0-9-]+', name) for name in (host_tag, cook_tag, label))
    assert seed in SEEDS and pulse in (0, 1) and apply in (0, 1)
    assert partition in (0, 1, 2) and series in (0, 1, 2)
    assert HOME.resolve() == HOME
    host = read(HOME / host_tag / 'result.json')
    cook = read(HOME / cook_tag / 'result.json')
    release = TREE / 'Samples/RenderVerseSamples/Release'
    stock = release / 'RenderVerseSamplesCooked.exe'
    exe = HOME / host_tag / 'RoomCamera.exe'
    shaders = HOME / cook_tag / 'shaders'
    dxil = HOME / cook_tag / 'dxil'
    package = release / 'Assets/AuthoredLivingRoomCooked'
    output = HOME / label
    assert exe.resolve() == exe and Path(host['image']) == exe
    pins = {stock: host['stock'], exe: host['imageSHA256'],
            FIXTURE: '8e0973dd5bbe51e7b80d0351a5b796a0fb317267e0076fec2ecfa8ff4362fa8f',
            package / 'catalog.json': '53146fe39a9d444e2193d7c3c37cc9925e088ce4888378087d71c5c920816bc3',
            package / 'renderverse-samples.json': '922493ceff34e95b84d311831f89ba58a2615b71a3513543ec9f99398994343a'}
    for root, files in ((shaders / 'DX12', cook['files']), (dxil, cook['dxil'])):
        pins.update({root / k: v for k, v in files.items()})
    assert len(cook['dxil']) == 8
    for path, value in pins.items():
        assert digest(path) == value, path
    output.mkdir()
    report = output / 'sample.json'
    capture = output / 'authored-living-room-deferred.ppm'
    argv = [str(stock), '--sample', 'authored-living-room', '--backend', 'dx12',
            '--cooked-shader-root', str(shaders), '--pipeline', 'deferred', '--render-path', 'direct',
            '--quality', 'high', '--view', 'hero', '--smoke', '--borderless-window',
            '--frames', '120', '--capture-tick', '120', '--fixed-delta', '0.0166666666666667',
            '--wait-ready', '--ready-timeout-ms', '1200000', '--ready-max-frames', '2400',
            '--width', '2560', '--height', '1440', '--screenshot', str(capture), '--report', str(report),
            '--diagnostics', '--validation', '--showcase-profile', 'cinematic',
            '--exposure-qualification-probe', '--room-gi', '--room-gi-point', '20',
            '--room-gi-point-cone', '--room-gi-seed', str(seed), '--room-gi-view', 'raw',
            '--room-exposure-ev100', '1']
    settings = dict(RVX_G271_SERIES=str(series), RVX_G27_PARTITION=str(partition),
                    RVX_G27_OUTPUT=str(output), RVX_G27_APPLY=str(apply), RVX_G27_PULSE=str(pulse),
                    RVX_G27_DXIL=str(dxil), RVX_VALIDATION_RUN_ID='g27-' + label,
                    RVX_VALIDATION_PRESET='win_x64_release',
                    RVX_VALIDATION_SOURCE_COMMIT=subprocess.check_output(['git', 'rev-parse', 'HEAD']).decode().strip(),
                    RVX_DX12_DEBUG_QUEUE_REPORT_PATH=str(output / 'native.json'))
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith('RVX_')}
    env['PATH'] = os.pathsep.join(map(str, [release, TREE / 'vcpkg_installed/x64-windows/bin', env['PATH']]))
    save(output / 'launch.json', dict(image=str(exe), executable=digest(exe), argv=argv, settings=settings,
         host=digest(HOME / host_tag / 'result.json'), cook=digest(HOME / cook_tag / 'result.json'),
         launcher=digest(__file__), cwd=str(release)))
    with (output / 'stdout.log').open('xb') as handle:
        result = subprocess.run(argv, executable=str(exe), cwd=release, env={**env, **settings},
                                stdout=handle, stderr=handle, timeout=360)
    assert result.returncode == 0, (result.returncode, label)
    data = read(report)
    native = read(output / 'native.json')
    assert data['validationRunId'] == settings['RVX_VALIDATION_RUN_ID'] and data['pass']
    assert not data['fallbackReasons'] and data['requestedBackend'] == data['backend'] == 'dx12'
    assert data['sampleName'] == 'authored-living-room' and data['actualRenderPath'] == 'direct'
    assert [data['width'], data['height']] == [2560, 1440] and data['showcaseProfile'] == 'cinematic'
    assert Path(data['catalogPath']) == package / 'catalog.json'
    composition = data['runtimeComposition']
    assert Path(composition['cookedShaderRoot']) == shaders
    assert composition['qualifiedCookedShaderProvider'] and not composition['sourceShaderFallbackEnabled']
    assert not list(shaders.glob('*.rvxshader'))
    assert all(native[k] for k in ('passed', 'debugLayerEnabled', 'available', 'readComplete', 'criticalMessagesVisible'))
    assert not any(native[k] for k in ('messageCount', 'retrievalMessageCount', 'discardedMessageCount',
                                        'warningCount', 'errorCount', 'corruptionCount', 'messages'))
    receipt = data['visualContractReceipt']
    assert receipt['satisfied'] and receipt['captureTick'] == 120 and receipt['cameraBookmarkId'] == 'hero'
    diag = data['renderDiagnostics']
    assert diag['diffuseGICompleted'] and diag['diffuseGIInvalidSamples'] == 0
    assert diag['pointBounce']['frameSequence'] == receipt['captureCarryingFrameSequence']
    assert capture.stat().st_size >= 2560 * 1440 * 3
    size = (output / 'frames.bin').stat().st_size
    assert size >= 120 * 127856 and size % 127856 == 0
    for path, value in pins.items():
        assert digest(path) == value, path
    if series:
        assert (output / 'trace.bin').stat().st_size == 40 + 104 * (116 + 140 * 112 * 3)
    save(output / 'result.json', {p.name: digest(p) for p in output.iterdir() if p.is_file()})
    print(label, size // 127856, 'frames', digest(capture), flush=True)


if __name__ == '__main__':
    if not __debug__:
        raise RuntimeError('Assertions are required for qualification')
    run(*sys.argv[1:4], *map(int, sys.argv[4:]))
