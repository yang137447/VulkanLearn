"""Build the local GI variant without altering the original scene draws."""

import argparse
import hashlib
import json
import math
import struct
from pathlib import Path


SCENE = Path('Maps/SC_surfel_sponza')
SOURCE = Path('ThirdParty/Khronos-glTF-Sample-Assets/Models/Sponza/glTF')
SOURCE_HASH = '646c10cbc8fab990ca29f363e90e2d65155f3a3569506852eb1434a9465b9501'
BUFFER_HASH = 'fdbdbfb6a76edeb6626f28a1401bc1536bb1c864131a64e90fbc3df2d2d191bd'
LEFT_CURTAIN_TRIANGLES = (348, 360, 361, 362, 363, 366, 367, 368, 369, 370, 382, 388, 410, 411, 413,
                          415, 416, 417, 418, 421, 427, 429, 430, 431, 432, 433, 434, 435, 436, 1235)


class OriginalGeometry:
    def __init__(self, source, scale):
        definition = (source / 'Sponza.gltf').read_bytes()
        self.buffer = (source / 'Sponza.bin').read_bytes()
        if hashlib.sha256(definition).hexdigest() != SOURCE_HASH or hashlib.sha256(
                self.buffer).hexdigest() != BUFFER_HASH:
            raise ValueError('Source topology is not the pinned original Sponza')
        self.gltf = json.loads(definition)
        self.scale = scale

    def accessor(self, index):
        accessor = self.gltf['accessors'][index]
        view = self.gltf['bufferViews'][accessor['bufferView']]
        types = {5123: 'H', 5125: 'I', 5126: 'f'}
        widths = {'SCALAR': 1, 'VEC3': 3}
        element = struct.Struct('<' + types[accessor['componentType']] * widths[accessor['type']])
        offset = accessor.get('byteOffset', 0) + view.get('byteOffset', 0)
        stride = view.get('byteStride', element.size)
        return [element.unpack_from(self.buffer, offset + index * stride)
                for index in range(accessor['count'])]

    def triangles(self, identifier):
        primitive = self.gltf['meshes'][0]['primitives'][identifier]
        vertices = [tuple(value * scale for value, scale in zip(position, self.scale))
                    for position in self.accessor(primitive['attributes']['POSITION'])]
        indices = [value for (value,) in self.accessor(primitive['indices'])]
        return [tuple(vertices[index] for index in indices[offset:offset + 3])
                for offset in range(0, len(indices), 3)]


def cross(first, second):
    return (first[1] * second[2] - first[2] * second[1],
            first[2] * second[0] - first[0] * second[2],
            first[0] * second[1] - first[1] * second[0])


def normal_vector(triangle):
    start, second, third = triangle
    return cross(tuple(value - origin for value, origin in zip(second, start)),
                 tuple(value - origin for value, origin in zip(third, start)))


def subtract(first, second):
    return tuple(left - right for left, right in zip(first, second))


def dot(first, second):
    return sum(left * right for left, right in zip(first, second))


def unit(vector):
    length = math.hypot(*vector)
    return tuple(value / length for value in vector)


def select_projected_receivers(triangles, pose, horizontal_fov_degrees, budget):
    eye, target = pose[:3], pose[3:]
    forward = unit(subtract(target, eye))
    right = unit(cross(forward, (0, 1, 0)))
    up = cross(right, forward)
    width, height = 96, 54
    focal = width / (2 * math.tan(math.radians(horizontal_fov_degrees) / 2))
    nearest = {}
    for identifier, triangle in enumerate(triangles):
        if dot(normal_vector(triangle), subtract(eye, triangle[0])) <= 0.0:
            continue
        camera = [tuple(dot(subtract(vertex, eye), axis) for axis in (right, up, forward))
                  for vertex in triangle]
        clipped = clip_polygon(camera, 2, 1.0, True)
        projected = [(width / 2 + focal * xpos / depth, height / 2 - focal * ypos / depth, 1 / depth)
                     for xpos, ypos, depth in clipped]
        for index in range(1, len(projected) - 1):
            start, middle, end = projected[0], projected[index], projected[index + 1]
            edge_one, edge_two = subtract(middle, start), subtract(end, start)
            determinant = edge_one[0] * edge_two[1] - edge_one[1] * edge_two[0]
            if abs(determinant) < 1e-9:
                continue
            for row in range(max(0, math.floor(min(start[1], middle[1], end[1]))),
                             min(height, math.ceil(max(start[1], middle[1], end[1])))):
                for column in range(max(0, math.floor(min(start[0], middle[0], end[0]))),
                                    min(width, math.ceil(max(start[0], middle[0], end[0])))):
                    offset_x, offset_y = column + 0.5 - start[0], row + 0.5 - start[1]
                    weight_one = (offset_x * edge_two[1] - offset_y * edge_two[0]) / determinant
                    weight_two = (edge_one[0] * offset_y - edge_one[1] * offset_x) / determinant
                    if min(weight_one, weight_two, 1 - weight_one - weight_two) < -1e-9:
                        continue
                    inverse_depth = start[2] + weight_one * edge_one[2] + weight_two * edge_two[2]
                    pixel = (column, row)
                    if pixel not in nearest or inverse_depth > nearest[pixel][0]:
                        nearest[pixel] = inverse_depth, identifier
    scores = {}
    for _, identifier in nearest.values():
        scores[identifier] = scores.get(identifier, 0) + 1
    selected = sorted(scores, key=lambda identifier: (-scores[identifier], identifier))[:budget]
    if not selected:
        raise ValueError('Receiver camera does not see a front-facing triangle')
    return [triangles[identifier] for identifier in selected]


def clip_polygon(polygon, axis, boundary, keep_above):
    if not polygon:
        return []
    output = []
    prior = polygon[-1]
    for vertex in polygon:
        prior_inside = prior[axis] >= boundary if keep_above else prior[axis] <= boundary
        inside = vertex[axis] >= boundary if keep_above else vertex[axis] <= boundary
        if inside != prior_inside:
            fraction = (boundary - prior[axis]) / (vertex[axis] - prior[axis])
            output.append(tuple(left + fraction * (right - left) for left, right in zip(prior, vertex)))
        if inside:
            output.append(vertex)
        prior = vertex
    return output


def clip_triangles(triangles, planes):
    output = []
    for triangle in triangles:
        polygon = triangle
        for axis, coordinate, above in planes:
            polygon = clip_polygon(polygon, axis, coordinate, above)
        for index in range(1, len(polygon) - 1):
            clipped = (polygon[0], polygon[index], polygon[index + 1])
            if math.hypot(*normal_vector(clipped)) > 1e-6:
                output.append(clipped)
    return output


def clip_xz(triangles, xmin, xmax, zmin, zmax):
    return clip_triangles(triangles, ((0, xmin, True), (0, xmax, False),
                                      (2, zmin, True), (2, zmax, False)))


def pillar_core(xmin, xmax, zmin, zmax, ground, top):
    foot = [(xmin, ground, zmin), (xmax, ground, zmin),
            (xmax, ground, zmax), (xmin, ground, zmax)]
    crown = [(xpos, top, zpos) for xpos, _, zpos in foot]
    triangles = []
    for index in range(4):
        following = (index + 1) % 4
        triangles.extend(((foot[index], foot[following], crown[following]),
                          (foot[index], crown[following], crown[index])))
    triangles.extend(((crown[0], crown[1], crown[2]), (crown[0], crown[2], crown[3])))
    return triangles


def make_proxy(geometry, omit_occluder=None):
    ground_tris = geometry.triangles(46)
    floor = clip_xz([tri for tri in ground_tris if normal_vector(tri)[1] > 0],
                    -930, -335, -174, 238)
    if not floor:
        raise ValueError('Original floor receiver region is empty')
    left_column = geometry.triangles(47)
    right_column = geometry.triangles(7)
    front_near = [left_column[index] for index in (205, 206, 207, 208)]
    front_far = [right_column[index] for index in (42, 43, 39, 40)]
    lit_faces = [left_column[index] for index in (31, 32)] + [
        right_column[index] for index in (46, 47)]
    drape = ((-745, 18, -216), (-537, 18, -216), (-537, 208, -216), (-745, 208, -216))
    balcony = clip_xz(geometry.triangles(9), -930, -335, 184.5, 370)
    occluders = {
        'balcony': balcony,
        'near-pillar': pillar_core(-822, -785, 138, 172, -1.9, 149),
        'far-pillar': pillar_core(-507, -485, 153, 176, -1.9, 149),
    }
    non_receiving = [triangle for key, triangles in occluders.items()
                     if key != omit_occluder for triangle in triangles]
    groups = [
        {'role': 'receiver', 'reflectance': [0.41, 0.33, 0.24], 'triangles': floor},
        {'role': 'receiver', 'reflectance': [0.39, 0.33, 0.27], 'triangles': front_near + front_far},
        {'role': 'source', 'reflectance': [0.39, 0.33, 0.27], 'triangles': lit_faces},
        {'role': 'source', 'reflectance': [0.31, 0.025, 0.015],
         'triangles': [(drape[0], drape[1], drape[2]), (drape[0], drape[2], drape[3])]},
        {'role': 'occluder', 'triangles': non_receiving},
    ]
    count = sum(len(group['triangles']) for group in groups)
    if not balcony or count > 96:
        raise ValueError(f'Invalid proxy balcony or triangle budget: {count}')
    return groups, count


def make_zoned_proxy(geometry, left_receivers=False, automatic_camera=None):
    groups, _ = make_proxy(geometry, 'balcony')
    groups[0]['triangles'] = clip_xz(
        [tri for tri in geometry.triangles(46) if normal_vector(tri)[1] > 0],
        -930, -335, -410, 412)
    upper_floor = clip_xz([tri for tri in geometry.triangles(9) if normal_vector(tri)[1] > 0],
                          -930, -335, -425, 412)
    walls = [tri for tri in geometry.triangles(37)
             if max(vertex[2] for vertex in tri) < -500 and normal_vector(tri)[2] > 0]
    lower_wall = clip_triangles(walls, ((0, -910, True), (0, -350, False),
                                         (1, 65, True), (1, 220, False)))
    upper_wall = clip_triangles(walls, ((0, -910, True), (0, -350, False),
                                         (1, 347, True), (1, 520, False)))
    if not all((groups[0]['triangles'], upper_floor, lower_wall, upper_wall)):
        raise ValueError('Missing original floor or gallery surface for Sponza zones')
    groups.extend([
        {'role': 'receiver', 'reflectance': [0.42, 0.36, 0.30], 'triangles': upper_floor},
        {'role': 'source', 'reflectance': [0.38, 0.31, 0.24], 'triangles': lower_wall + upper_wall},
    ])
    if left_receivers or automatic_camera:
        curtain = geometry.triangles(66)
        patch = (select_projected_receivers(curtain, *automatic_camera, len(LEFT_CURTAIN_TRIANGLES))
                 if automatic_camera else [curtain[index] for index in LEFT_CURTAIN_TRIANGLES])
        if left_receivers and any(normal_vector(triangle)[2] <= 0 for triangle in patch):
            raise ValueError('Left curtain patch must face the atrium')
        groups.append({'role': 'receiver', 'reflectance': [0.31, 0.025, 0.015], 'triangles': patch})
    count = sum(len(group['triangles']) for group in groups)
    if count > 96:
        raise ValueError(f'Sponza zones exceed the proxy triangle budget: {count}')
    return groups, count


def main():
    repository = Path(__file__).resolve().parents[3]
    config = json.loads((repository / 'config/config.json').read_bytes())
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--resource-root', type=Path, default=repository / config['resourcePath'])
    variants = parser.add_mutually_exclusive_group()
    variants.add_argument('--omit-occluder', choices=('near-pillar', 'far-pillar', 'balcony'),
                        help='Write a temporary validation scene without one GI occluder')
    variants.add_argument('--zones', action='store_true', help='Write the separate four-region Sponza scene')
    variants.add_argument('--zones-left-receivers', action='store_true',
                          help='Write the four-region control with original left curtain receiver geometry')
    variants.add_argument('--zones-auto-receivers', action='store_true',
                          help='Select original curtain receiver triangles by projected coverage')
    variants.add_argument('--zones-incremental-receivers', action='store_true',
                          help='Write the camera-activated receiver experiment and its frozen control')
    options = parser.parse_args()
    resource_root = options.resource_root.resolve()
    scene = json.loads((resource_root / SCENE / 'SC_surfel_sponza.json').read_bytes())
    placement, = (item for item in scene['objects'] if item['type'] == 'mesh')
    if placement['position'] != [0, 0, 0] or placement['rotation'] != [0, 0, 0]:
        raise ValueError('Proxy extraction expects the pinned Sponza placement')
    geometry = OriginalGeometry(resource_root / SOURCE, placement['scale'])
    scene['name'] = 'Crytek Sponza (Local Surfel GI)'
    scene['description'] = '原版 Sponza 局部 Surfel GI 验证：可见资产、相机和照明与关闭基线相同；只给近处回廊裁取原版地板及柱面接收样本，独立指定遮挡代理，不是论文复现。'
    scene['surfelGi'] = True
    scene['surfelGiVisibility'] = 'hybrid'
    if options.zones or options.zones_left_receivers or options.zones_auto_receivers or options.zones_incremental_receivers:
        scene['name'] = 'Crytek Sponza (Four Surfel GI Zones)'
        scene['description'] = '原版 Sponza 四区 Surfel GI 工程验证：中庭、左右回廊和二层独立渐进发布，保留原版表面与光照，不是论文复现或全场景覆盖。'
        scene['surfelGiZones'] = {'leftEndZCm': -136, 'rightBeginZCm': 132, 'upperBeginYCm': 266}
        automatic_camera = None
        if options.zones_auto_receivers or options.zones_incremental_receivers:
            camera, = (item for item in scene['objects'] if item['type'] == 'camera')
            automatic_camera = ((-710, 152, -205, -560, 0, -354), camera['fov'])
        scene['surfelGiProxy'], count = make_zoned_proxy(geometry, options.zones_left_receivers, automatic_camera)
        destination = resource_root / SCENE / 'SC_surfel_sponza_gi_zones.json'
        if options.zones_left_receivers:
            scene['name'] = 'Crytek Sponza (Left Curtain GI Receivers)'
            scene['description'] += '追加左侧红帘原始褶皱接收面，用于对照局部接收覆盖；非全帘覆盖。'
            destination = resource_root / SCENE / 'SC_surfel_sponza_gi_zones_left_receivers.json'
        elif options.zones_incremental_receivers:
            scene['name'] = 'Crytek Sponza (Incremental Curtain GI)'
            scene['description'] += '红帘代理样本只在镜头靠近时分批加入接收查询。'
            destination = resource_root / 'Generated/Validation/QA_sponza_gi_incremental.json'
            destination.parent.mkdir(parents=True, exist_ok=True)
            frozen = destination.with_name('QA_sponza_gi_incremental_frozen.json')
            scene['surfelGiProxy'][-1]['role'] = 'source'
            frozen.write_text(json.dumps(scene, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
            generated = json.loads(json.dumps(scene))
            camera, = (item for item in generated['objects'] if item['type'] == 'camera')
            camera['position'] = [-2000, 150, 24]
            camera['look_at'] = [-3000, 150, 24]
            generated['name'] = 'Crytek Sponza (GBuffer Generated Receivers)'
            generated['description'] = '无预留接收点的 GBuffer 自动补点验证；保留静态光源与遮挡代理。'
            destination.with_name('QA_sponza_gi_generated.json').write_text(
                json.dumps(generated, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
            playable = json.loads(json.dumps(generated))
            playable['name'] = 'Sponza Surfel GI Playtest'
            playable['description'] = '第三人称试玩：使用 Sponza 原模型的静态网格碰撞，在现有 GI 网格内由 GBuffer 自动生成接收点。'
            playable['surfelGiProxy'][0]['role'] = 'source'
            geometry_index, = (index for index, item in enumerate(playable['objects']) if item['type'] == 'mesh')
            level_mesh = playable['objects'][geometry_index]
            playable['objects'][geometry_index] = {
                'type': 'blueprintInstance', 'id': 'sponza_level', 'name': level_mesh['name'],
                'class': 'ThirdPerson.ThirdPersonStaticBlueprint', 'position': level_mesh['position'],
                'rotation': level_mesh['rotation'], 'scale': level_mesh['scale'], 'properties': {},
                'components': [{'id': 'visual', 'type': 'mesh', 'modelPath': level_mesh['modelPath']}],
                'physics': {'motion': 'static', 'shape': 'mesh', 'component': 'visual'},
            }
            camera, = (item for item in playable['objects'] if item['type'] == 'camera')
            camera['position'] = [-1100, 170, 5]
            camera['look_at'] = [-490, 75, 5]
            camera['exposure']['ev100'] = 10
            environment, = (item for item in playable['objects'] if item['type'] == 'environment')
            environment['name'] = 'Playtest Fill'
            template = json.loads((resource_root / 'Maps/SC_third_person/SC_third_person_playground.json').read_bytes())
            sky, = (item['environment'] for item in template['objects'] if item['type'] == 'environment')
            sky_parameters = dict(sky['skyParameters'], sunIntensity=0,
                                  zenithColor=[0.30, 0.35, 0.43], horizonColor=[0.44, 0.42, 0.38],
                                  groundColor=[0.19, 0.17, 0.15])
            environment['environment'] = {
                'type': 'proceduralSky', 'cubeSize': 128, 'intensity': 180, 'skyParameters': sky_parameters,
            }
            playable['objects'].append({
                'type': 'blueprintInstance', 'id': 'player', 'name': 'Third Person Player',
                'blueprintPath': 'Maps/SC_third_person/Blueprints/BP_third_person_character.json',
                'position': [-805, 90, 0], 'rotation': [0, -90, 0], 'scale': [1, 1, 1],
                'properties': {'WalkSpeed': 120, 'RunSpeed': 270},
            })
            destination.with_name('QA_sponza_gi_playable.json').write_text(
                json.dumps(playable, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
            scene['surfelGiProxy'][-1]['role'] = 'reservedReceiver'
            destination.write_text(json.dumps(scene, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
            scene['name'] = 'Crytek Sponza (Expanded Incremental GI)'
            scene['description'] += '二层地板也由镜头触发接收点发布。'
            scene['surfelGiProxy'][5]['role'] = 'reservedReceiver'
            destination = destination.with_name('QA_sponza_gi_incremental_expanded.json')
        elif options.zones_auto_receivers:
            scene['name'] = 'Crytek Sponza (Projected Curtain GI Receivers)'
            scene['description'] += '红帘接收面由固定相机投影覆盖排序自动选取，属于有界离线实验。'
            destination = resource_root / 'Generated/Validation/QA_sponza_gi_zones_auto_receivers.json'
    elif options.omit_occluder:
        scene['surfelGiProxy'], count = make_proxy(geometry, options.omit_occluder)
        scene['description'] += f' 遮挡对照只移除 GI 代理 {options.omit_occluder}。'
        destination = resource_root / 'Generated/Validation' / f'QA_sponza_gi_without_{options.omit_occluder}.json'
    else:
        scene['surfelGiProxy'], count = make_proxy(geometry)
        destination = resource_root / SCENE / 'SC_surfel_sponza_gi.json'
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_text(json.dumps(scene, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
    print(f'{count} triangles in {len(scene["surfelGiProxy"])} proxy groups: {destination}')


if __name__ == '__main__':
    main()
