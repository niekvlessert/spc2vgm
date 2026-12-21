from zipfile import ZipFile
from pathlib import Path

root = Path('build-web/test-fixtures')
with ZipFile(root / 'browser-output-fur.zip') as archive:
    assert archive.testzip() is None
    assert set(archive.namelist()) == {'Tone.fur', '_conversion-report.txt'}
    fur = archive.read('Tone.fur')
    assert fur[:16] == b'-Furnace module-'
    assert int.from_bytes(fur[16:18], 'little') == 157
    assert b'INFO' in fur and b'INS2' in fur and b'SMP2' in fur and b'PATN' in fur
    assert '1 converted, 0 failed.' in archive.read('_conversion-report.txt').decode()

with ZipFile(root / 'browser-output-vgm.zip') as archive:
    assert archive.testzip() is None
    assert set(archive.namelist()) == {'Tone.vgm', '_conversion-report.txt'}
    vgm = archive.read('Tone.vgm')
    assert vgm[:4] == b'Vgm '
    assert int.from_bytes(vgm[0x18:0x1c], 'little') == 441000
    assert int.from_bytes(vgm[0x60:0x64], 'little') == 33868800
    assert '1 converted, 0 failed.' in archive.read('_conversion-report.txt').decode()
print('Browser download: valid Fur and OPL4 VGM ZIPs, conversion reports')
