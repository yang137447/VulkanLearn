"""Prepare VulkanLearn bindings for the pinned, locally downloaded Crytek Sponza."""

import argparse
import hashlib
import json
import shutil
from pathlib import Path

from PIL import Image


SCENE = Path('Maps/SC_surfel_sponza')
UPSTREAM = Path('ThirdParty/Khronos-glTF-Sample-Assets/Models/Sponza')
MATERIAL = 'shader/glsl/M_pbr.json'
GEOMETRY_HASHES = {
    'Sponza.gltf': '646c10cbc8fab990ca29f363e90e2d65155f3a3569506852eb1434a9465b9501',
    'Sponza.bin': 'fdbdbfb6a76edeb6626f28a1401bc1536bb1c864131a64e90fbc3df2d2d191bd',
}


def write_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')


class SponzaImport:
    def __init__(self, resource_root, material_template):
        self.root = resource_root
        self.material_template = material_template
        self.source = resource_root / UPSTREAM / 'glTF'
        for filename, expected_hash in GEOMETRY_HASHES.items():
            actual_hash = hashlib.sha256((self.source / filename).read_bytes()).hexdigest()
            if actual_hash != expected_hash:
                raise ValueError(f'Unexpected upstream revision for {filename}')
        self.gltf = json.loads((self.source / 'Sponza.gltf').read_bytes())
        self.textures = {}

    def bind_texture(self, binding, role, factors=(1, 1)):
        if binding.get('texCoord', 0) != 0:
            raise ValueError(f'{role} does not select UV0')
        texture = self.gltf['textures'][binding['index']]
        image_index = texture['source']
        key = (image_index, role, factors)
        if key in self.textures:
            return self.textures[key]
        source = self.source / self.gltf['images'][image_index]['uri']
        name = f'T_sponza_{image_index:02d}_{role}'
        if role == 'Param' and factors != (1, 1):
            name += '_' + hashlib.sha256(repr(factors).encode()).hexdigest()[:8]
        file_extension = '.png' if role == 'Param' else source.suffix
        target = SCENE / 'Source/Textures' / (name + file_extension)
        target_file = self.root / target
        target_file.parent.mkdir(parents=True, exist_ok=True)
        if role == 'Param':
            with Image.open(source) as image:
                _, roughness, metallic = image.convert('RGB').split()
                roughness = roughness.point([round(value * factors[0]) for value in range(256)])
                metallic = metallic.point([round(value * factors[1]) for value in range(256)])
                ao = Image.new('L', image.size, 255)
                Image.merge('RGB', (roughness, metallic, ao)).save(target_file)
        else:
            shutil.copyfile(source, target_file)
        descriptor = {
            'name': name,
            'type': 'texture',
            'source': target.as_posix(),
            'colorSpace': 'srgb' if role == 'BaseColor' else 'linear',
            'mipmaps': True,
            'filter': 'linear',
            'wrapMode': 'repeat',
        }
        if role == 'Param':
            descriptor['channelsDescription'] = {'r': 'roughness', 'g': 'metallic', 'b': 'ao'}
        descriptor_path = SCENE / 'Textures' / (name + '.json')
        write_json(self.root / descriptor_path, descriptor)
        self.textures[key] = descriptor_path.as_posix()
        return self.textures[key]

    def bind_material(self, slot, material):
        pbr = material['pbrMetallicRoughness']
        roughness = pbr.get('roughnessFactor', 1)
        metallic = pbr.get('metallicFactor', 1)
        textures = {'albedoMap': self.bind_texture(pbr['baseColorTexture'], 'BaseColor')}
        macros = {'USE_ALBEDO_MAP': 1}
        if 'normalTexture' in material:
            normal = material['normalTexture']
            if normal.get('scale', 1) != 1:
                raise ValueError('Unexpected Sponza normal scale')
            textures['normalMap'] = self.bind_texture(normal, 'Normal')
            macros['USE_NORMAL_MAP'] = 1
        if 'metallicRoughnessTexture' in pbr:
            textures['pbrParamMap'] = self.bind_texture(
                pbr['metallicRoughnessTexture'], 'Param', (roughness, metallic))
            macros['USE_PBR_MAP'] = 1
        mode = material.get('alphaMode', 'OPAQUE')
        if mode not in ('OPAQUE', 'MASK'):
            raise ValueError(f'Unexpected Sponza alpha mode: {mode}')
        render_states = {
            'renderMode': 'OpaqueClip' if mode == 'MASK' else 'Opaque',
            'cullMode': 'None' if material.get('doubleSided', False) else 'Back',
        }
        parameters = {'u_tintColor': pbr.get('baseColorFactor', [1, 1, 1, 1])}
        if 'pbrParamMap' not in textures:
            parameters['u_pbrFactors'] = [roughness, metallic, 1, 0]
        if mode == 'MASK':
            parameters['u_alphaClipThreshold'] = material.get('alphaCutoff', 0.5)
        instance = {
            'name': slot,
            'type': 'materialInstance',
            'material': MATERIAL,
            'textures': textures,
        }
        overrides = {
            'renderStateOverrides': {name: value for name, value in render_states.items()
                                     if value != self.material_template['renderStates'][name]},
            'macros': {name: value for name, value in macros.items()
                       if value != self.material_template['macros'][name]},
            'parameters': {name: value for name, value in parameters.items()
                           if value != self.material_template['parameters'][name]['default']},
        }
        instance.update((name, value) for name, value in overrides.items() if value)
        path = SCENE / 'Materials' / f'MI_{slot}.json'
        write_json(self.root / path, instance)
        return {'name': slot, 'materialInstancePath': path.as_posix()}

    def run(self):
        gltf = self.gltf
        node, = gltf['nodes']
        mesh, = gltf['meshes']
        if node.keys() != {'mesh', 'scale'} or node['mesh'] != 0 or any(
                abs(scale - 0.008) > 1e-8 for scale in node['scale']):
            raise ValueError('Unexpected Sponza node layout')
        scene = json.loads((self.root / SCENE / 'SC_surfel_sponza.json').read_bytes())
        placement, = (item for item in scene['objects'] if item['type'] == 'mesh')
        if placement['scale'] != [round(scale * 100, 6) for scale in node['scale']]:
            raise ValueError('Scene placement must carry the original node scale in centimetres')
        if scene.get('surfelGi', False):
            raise ValueError('The Sponza baseline must not opt into Surfel GI')
        slot_order = dict.fromkeys(primitive['material'] for primitive in mesh['primitives'])
        names = [f'Sponza_{index:02d}' for index in range(len(gltf['materials']))]
        slots = [self.bind_material(names[index], gltf['materials'][index]) for index in slot_order]
        runtime = {key: value for key, value in gltf.items()
                   if key not in ('images', 'textures', 'samplers', 'materials', 'nodes')}
        runtime['materials'] = [{'name': name} for name in names]
        runtime['nodes'] = [{'mesh': 0}]
        geometry = SCENE / 'Source/Sponza.runtime.gltf'
        write_json(self.root / geometry, runtime)
        shutil.copyfile(self.source / 'Sponza.bin', self.root / SCENE / 'Source/Sponza.bin')
        write_json(self.root / SCENE / 'Meshes/SM_sponza.json', {
            'name': 'Crytek Sponza',
            'type': 'mesh',
            'modelDataPath': geometry.as_posix(),
            'materialSlots': slots,
        })
        print(f'{len(mesh["primitives"])} primitives, {len(slots)} material slots, {len(self.textures)} textures')


def main():
    repository = Path(__file__).resolve().parents[3]
    config = json.loads((repository / 'config/config.json').read_bytes())
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--resource-root', type=Path, default=repository / config['resourcePath'])
    options = parser.parse_args()
    material_template = json.loads((repository / MATERIAL).read_bytes())
    SponzaImport(options.resource_root.resolve(), material_template).run()


if __name__ == '__main__':
    main()
