"""Regression for authored odd-sized PNGs becoming invalid native BC textures."""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
import zlib


def png(width, height):
    def chunk(tag, data):
        return struct.pack('>I', len(data))+tag+data+struct.pack('>I', zlib.crc32(tag+data)&0xffffffff)
    rows=b''.join(b'\0'+bytes([127,100,80,255])*width for _ in range(height))
    return b'\x89PNG\r\n\x1a\n'+chunk(b'IHDR',struct.pack('>IIBBBBB',width,height,8,6,0,0,0))+chunk(b'IDAT',zlib.compress(rows))+chunk(b'IEND',b'')


class PortableModelTextureCook(unittest.TestCase):
    def test_preserves_unaligned_texels_and_keeps_aligned_bc(self):
        fixture=Path(__file__).resolve().parents[1]/'Fixtures/ModelViewer/PBRMaterialSwatch.gltf'
        for width,height in ((3,5),(1,1),(4,4)):
            with self.subTest(extent=(width,height)), tempfile.TemporaryDirectory(dir=ARGS.build_root) as directory:
                root=Path(directory);source=root/'source';source.mkdir()
                model=json.loads(fixture.read_text())
                model['images']=[{'uri':'image.png'} for _ in model['images']]
                (source/'image.png').write_bytes(png(width,height))
                (source/'scene.gltf').write_text(json.dumps(model),encoding='utf-8')
                result=subprocess.run([ARGS.cook,'--source',str(source),'--output',str(root/'cooked'),
                    '--model-only','--non-recursive','--fail-on-errors'],capture_output=True,text=True)
                self.assertEqual(result.returncode,0,result.stdout+result.stderr)
                textures=list((root/'cooked').rglob('texture_*.rva'))
                self.assertTrue(textures)
                for texture in textures:
                    header,payload=texture.read_bytes().split(b'RVX_TEXTURE_DATA_BEGIN\n',1)
                    values=dict(line.split('=',1) for line in header.decode().splitlines() if '=' in line)
                    self.assertEqual((int(values['width']),int(values['height'])),(width,height))
                    if width%4 or height%4:
                        self.assertEqual(values['format'],'RGBA8')
                        self.assertEqual(values['compression'],'UncompressedRGBA')
                        self.assertEqual(payload[:4],bytes([127,100,80,255]))
                    else:
                        self.assertIn(values['format'],('BC5','BC7'))


if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('--cook',required=True)
    parser.add_argument('--build-root',required=True)
    ARGS,remaining=parser.parse_known_args()
    unittest.main(argv=[__file__,*remaining])
