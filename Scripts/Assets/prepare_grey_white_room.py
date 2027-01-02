"""Prepare the authored camera and PBRT-v4 environment for RenderVerseX, without changing scene geometry."""
import argparse
import hashlib
import json
import math
from pathlib import Path

import numpy as np
from generate_external_asset_catalog_v4 import asset_content_id, dependency_identity, self_identity, sha256, sorted_records


def equal_area_uv(direction):
    """Clarberg equal-area sphere/square map, exact atan rather than a polynomial.

    Mathematical mapping reference: pbrt-v4 util/math.cpp EqualAreaSphereToSquare.
    The source environment is a PBRT-v4 equal-area image, not an equirectangle.
    """
    x,y,z = np.moveaxis(direction, -1, 0)
    radius = np.sqrt(np.maximum(0, 1-np.abs(z)))
    phi = np.arctan2(np.abs(y),np.abs(x)) * (2/math.pi)
    u,v = radius*(1-phi),radius*phi
    south = z < 0
    u,v = np.where(south,1-v,u),np.where(south,1-u,v)
    return np.stack(((np.copysign(u,x)+1)*.5,(np.copysign(v,y)+1)*.5),axis=-1)


def read_pfm(path):
    with path.open('rb') as source:
        if source.readline().strip() != b'PF': raise ValueError('Expected RGB PFM')
        width,height = map(int,source.readline().split())
        scale = float(source.readline())
        if width <= 0 or height <= 0 or width*height > 16777216 or scale == 0:
            raise ValueError('Invalid PFM extent/scale')
        data = np.frombuffer(source.read(),dtype='<f4' if scale < 0 else '>f4')
        if data.size != width*height*3 or not np.isfinite(data).all():
            raise ValueError('Malformed/nonfinite PFM payload')
        return np.flipud(data.reshape(height,width,3)).astype(np.float64)*abs(scale)


def write_environment(source, matrix, output, width=2048, height=1024):
    # PBRT transforms are column-major, mapping light-local directions to world.
    transform = np.array(matrix,dtype=np.float64).reshape(4,4).T[:3,:3]
    if not np.allclose(transform.T@transform,np.eye(3),atol=1e-5):
        raise ValueError('Only an orthonormal environment transform is supported')
    output.parent.mkdir(parents=True,exist_ok=True)
    with output.open('xb') as target:
        target.write(f'#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y {height} +X {width}\n'.encode('ascii'))
        phi = ((np.arange(width)+.5)/width*2-1)*math.pi
        for row in range(height):
            theta = (.5-(row+.5)/height)*math.pi
            world = np.stack((np.cos(phi)*math.cos(theta),np.full(width,math.sin(theta)),np.sin(phi)*math.cos(theta)),axis=-1)
            uv = equal_area_uv(world@transform)
            xy = uv*np.array([source.shape[1],source.shape[0]])-.5
            lo = np.floor(xy).astype(int)
            weight = xy-lo
            hi = lo+1
            lo = np.maximum(lo,0); hi=np.maximum(hi,0)
            lo[:,0]=np.minimum(lo[:,0],source.shape[1]-1);lo[:,1]=np.minimum(lo[:,1],source.shape[0]-1)
            hi[:,0]=np.minimum(hi[:,0],source.shape[1]-1);hi[:,1]=np.minimum(hi[:,1],source.shape[0]-1)
            wx,wy=weight[:,0,None],weight[:,1,None]
            rgb=(source[lo[:,1],lo[:,0]]*(1-wx)+source[lo[:,1],hi[:,0]]*wx)*(1-wy)+(source[hi[:,1],lo[:,0]]*(1-wx)+source[hi[:,1],hi[:,0]]*wx)*wy
            rgb=np.maximum(rgb,0)
            maximum=rgb.max(axis=1)
            _,exponent=np.frexp(maximum)
            scale=np.ldexp(np.full(width,256.0),-exponent)
            encoded=np.zeros((width,4),dtype=np.uint8)
            valid=maximum>1e-32
            encoded[valid,:3]=np.clip(rgb[valid]*scale[valid,None],0,255).astype(np.uint8)
            encoded[valid,3]=(exponent[valid]+128).astype(np.uint8)
            target.write(bytes([2,2,width>>8,width&255]))
            for channel in range(4):
                for start in range(0,width,128):
                    block=encoded[start:start+128,channel].tobytes()
                    target.write(bytes([len(block)]));target.write(block)


def prepare(root):
    root=root.resolve(strict=True)
    receipt=json.loads((root/'acquisition.json').read_text(encoding='utf-8-sig'))
    for record in receipt['files']:
        path=(root/record['path']).resolve(strict=True)
        if not path.is_relative_to(root) or path.stat().st_size!=record['byteCount'] or sha256(path)!=record['sha256']:
            raise ValueError('Downloaded scene bytes changed')
    document=json.loads((root/'living_room_extended.gltf').read_text())
    light=document['extras']['pbrt']['light_sources'][0]
    if light['pbrt']!='infinite':raise ValueError('Unexpected authored lighting')
    environment=root/'environment/Sky19-world.hdr'
    source=read_pfm(root/'Sky19.pfm')
    if not environment.exists(): write_environment(source,light['pbrt_transform'],environment)
    camera_node=next(node for node in document['nodes'] if 'camera' in node)
    # Resolve the complete authored hierarchy rather than framing its AABB.
    camera_index=document['nodes'].index(camera_node)
    def local_matrix(node):
        if 'matrix' in node:return np.array(node['matrix']).reshape(4,4).T
        x,y,z,w=node.get('rotation',[0,0,0,1])
        result=np.eye(4)
        result[:3,:3]=np.array([[1-2*(y*y+z*z),2*(x*y-z*w),2*(x*z+y*w)],
            [2*(x*y+z*w),1-2*(x*x+z*z),2*(y*z-x*w)],
            [2*(x*z-y*w),2*(y*z+x*w),1-2*(x*x+y*y)]])@np.diag(node.get('scale',[1,1,1]))
        result[:3,3]=node.get('translation',[0,0,0])
        return result
    matrix=local_matrix(camera_node)
    visited={camera_index}
    while True:
        parents=[i for i,n in enumerate(document['nodes']) if camera_index in n.get('children',[])]
        if not parents:break
        if len(parents)!=1 or parents[0] in visited:raise ValueError('Ambiguous/cyclic camera hierarchy')
        camera_index=parents[0];visited.add(camera_index)
        matrix=local_matrix(document['nodes'][camera_index])@matrix
    position=matrix[:3,3].tolist()
    forward=-matrix[:3,2]/np.linalg.norm(matrix[:3,2])
    target=(matrix[:3,3]+forward).tolist()
    perspective=document['cameras'][camera_node['camera']]['perspective']
    camera={'position':position,'target':target,'verticalFieldOfViewDegrees':math.degrees(perspective['yfov']),
            'nearPlane':perspective['znear'],'farPlane':perspective['zfar']}
    (root/'camera.json').write_text(json.dumps(camera,indent=2)+'\n',encoding='utf-8')
    def record(relative,purpose):
        path=root/relative
        return {'path':relative,'purpose':purpose,'byteCount':path.stat().st_size,'sha256':sha256(path)}
    assets=[]
    for asset_id,kind,relative in [('grey-white-room-source','model','living_room_extended.gltf'),
                                  ('grey-white-room-environment-source','environment','environment/Sky19-world.hdr')]:
        records=[record(relative,'runtime-root'),record('LICENSE.txt','license')]
        if kind=='model':records.append(record('living_room.bin','runtime-dependency'))
        records=sorted_records(records)
        root_record=next(r for r in records if r['purpose']=='runtime-root')
        assets.append({'id':asset_id,'kind':kind,'path':relative,'usagePolicy':'optional-nightly','qualificationEligible':False,
            'license':{'spdxId':'CC-BY-3.0','file':'LICENSE.txt','coverage':'complete-declared-package'},
            'source':{'name':'The Grey & White Room','uri':'https://benedikt-bitterli.me/resources/','author':'Wig42; glTF adaptation by ErfanMo77','version':receipt['commit']},
            'attribution':'The Grey & White Room by Wig42, CC-BY-3.0: https://creativecommons.org/licenses/by/3.0/ . glTF adaptation: https://github.com/ErfanMo77/gltf-research-scenes',
            'modificationNotice':'Geometry/material layout unchanged; PBRT equal-area environment reprojected with authored transform to world-aligned RGBE HDR. No tone mapping or exposure baked. Raster rendering is not equivalent to the original path-traced reference.',
            'redistributable':True,'files':records,'assetContentId':asset_content_id(records),
            'contentIdentity':dependency_identity(records) if kind=='model' else self_identity(root_record)})
    (root/'catalog.json').write_text(json.dumps({'schemaId':'RVX.SampleAssetCatalog','schemaVersion':4,'assets':assets},indent=2)+'\n',encoding='utf-8')
    print(json.dumps({'camera':camera,'sourceRadianceMax':float(source.max()),'sourceRadianceMean':float(source.mean()),'negativeSourceSamples':int((source<0).sum()),'environmentSha256':sha256(environment)}))


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root',type=Path,required=True)
    prepare(parser.parse_args().root)
