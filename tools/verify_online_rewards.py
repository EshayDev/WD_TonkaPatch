"""Check the production unlock table against vanilla WD1 archives / an RE dump.

Reads game files only. No game, profile, save, or platform achievement is changed.
Usage: python tools/verify_online_rewards.py <data_win64> [--image WD_unpacked.exe]
"""
import argparse
import json
from pathlib import Path
import re
import struct
import xml.etree.ElementTree as ET

from watchdogs_data import Archive, BinaryObject, crc

ROOT = Path(__file__).resolve().parents[1]


def check(condition, message):
    if not condition:
        raise ValueError(message)


def number(node, field):
    return int.from_bytes(node.fields[crc(field)], 'little')


def label(node):
    return node.fields[crc('text_hidName')].rstrip(b'\0').decode()


def inspect(data_dir, image=None):
    archives = [Archive(data_dir / name) for name in ('patch1.fat', 'patch.fat', 'common.fat')]

    def resource(name):
        for archive in archives:
            value = archive.read(name)
            if value is not None:
                return value
        raise ValueError('Missing ' + name)

    def library(name):
        nodes = BinaryObject(resource('generated/databases/generic/' + name)).root.children
        return {number(node, 'hidKey'): node for node in nodes}

    lists, items, access = (library(name) for name in ('itemlists.lib', 'items.lib', 'accessid.lib'))
    # Expected vanilla bundles and their contents, independently of the C++ table.
    expected = {
        'APSRewards.TailingInvasion01': ['Weapon.Shotguns.SG590'],
        'APSRewards.TailingInvasion05': ['Weapon.SMGs.Vector45ACP.SpecOps'],
        'APSRewards.HackingInvasion01': ['Weapon.AssaultRifles.OCP11'],
        'APSRewards.HackingInvasion05': ['Weapon.SMGs.MP9mm'],
        'APSRewards.OnlineRace07': ['CarHackingRewards.Generic.Speed.Speed_05_Reward'],
        'APSRewards.DecryptionContractKit1': [],
        'APSRewards.DecryptionContractKit2': [],
        'APSRewards.DecryptionContractKit3': [],
        'APSRewards.HackingInvasion10': [],
        'APSRewards.TailingInvasion10': [],
        'APSRewards.OnlineRace10': [],
    }
    table = (ROOT / 'src/hooks/online_rewards_data.hpp').read_text()
    entries = re.findall(r'\{"([^"]+)",\s*"ItemLists\.(\d+)",\s*'
                         r'"AccessId\.(\d+)",\s*(true|false)\}', table)
    check(len(entries) == 11, 'Expected all eleven production reward entries')
    seen = set()
    report = {'rewards': [], 'perks': [], 'achievements': []}
    for display, list_key, access_key, achievement in entries:
        bundle = lists[int(list_key)]
        name = label(bundle)
        check(name in expected and name not in seen, 'Unexpected/duplicate bundle ' + name)
        seen.add(name)
        contents = [items[number(node, 'itemsItemDBObject')] for node in bundle.child('Items').children]
        types = [item.fields[crc('text_itemdescriptorItemDescriptor')].rstrip(b'\0').decode()
                 for item in contents]
        check(all(t in ('ItemDescriptorWeapon', 'ItemDescriptorCar', 'ItemDescriptorAccessId')
                  for t in types), 'Bundle contains something besides items/unlock flags: ' + name)
        actual_items = [label(item) for item, kind in zip(contents, types)
                        if kind != 'ItemDescriptorAccessId']
        check(actual_items == expected[name], 'Unexpected content in ' + name)
        flags = [number(item.child('ItemDescriptor'), 'accessidAccessId')
                 for item, kind in zip(contents, types) if kind == 'ItemDescriptorAccessId']
        check(flags == [int(access_key)], 'Wrong completion flag for ' + name)
        check(int(access_key) in access, 'Flag does not exist in vanilla accessid.lib')
        check((achievement == 'true') == name.endswith(('HackingInvasion10', 'TailingInvasion10',
                                                       'OnlineRace10')), 'Wrong achievement category')
        report['rewards'].append({'name': display, 'bundle': name, 'key': int(list_key),
                                  'access': int(access_key), 'items': actual_items})
    check(seen == expected.keys(), 'Missing online reward bundle')

    node_keys = [int(n) for n in re.findall(r'(\d+)U',
                 re.search(r'reward_nodes\s*\{(.*?)\};', table, re.S).group(1))]
    node_names = ['TailingInvasion01', 'TailingInvasion05', 'HackingInvasion01',
                  'HackingInvasion05', 'OnlineRaces07', 'DecryptionContract03',
                  'DecryptionContract05', 'DecryptionContract10', 'TailingInvasion10',
                  'HackingInvasion10', 'OnlineRaces10']
    nodes = library('playerprogressionnode.lib')
    check(len(node_keys) == len(node_names), 'Missing UI reward node')
    for key, name in zip(node_keys, node_names):
        check(label(nodes[key]) == 'APSOnlineMissions.' + name, 'Wrong UI reward node ' + name)
    report['reward_nodes'] = dict(zip(node_names, node_keys))

    settings = BinaryObject(resource('generated/databases/generic/playerprogressionsystem_232d1c9e.obj'))
    perks = settings.root.child('MultiPlayer').child('Notoriety').child('NotorietyPerks')
    refs = [child.child('NotorietyPerk') for child in perks.children]
    keys = [number(node, 'perkdescsinglePerk') for node in refs]
    check([number(node, 'uiRequiredPoints') for node in refs] == [500, 2000, 5000, 7500, 10000, 12500],
          'Unexpected vanilla notoriety thresholds')
    cpp_perks = re.search(r'perks\s*\{(.*?)\};', table, re.S).group(1)
    check(keys == [int(n) for n in re.findall(r'(\d+)U', cpp_perks)], 'Wrong perk whitelist')
    descriptors = library('perkssingleplayer.lib')
    report['perks'] = [{'name': label(descriptors[key]), 'key': key} for key in keys]

    awards = ET.fromstring(resource('engine/settings/win64/playerawards.xml'))
    achievement_table = re.search(r'auto\s+achievements\s*=.*?\(\{(.*?)\}\);', table, re.S).group(1)
    cpp_awards = {int(index): name for index, name in re.findall(r'\{(\d+),\s*"([^"]+)"\}', achievement_table)}
    expected_stats = {'Hackification': 'Stat_HackingContracts_Completed',
                      'Piggyback': 'Stat_Tailing_TailingCompleted',
                      'Superhighway': 'Stat_Race_Completed'}
    check(set(cpp_awards.values()) == expected_stats.keys(), 'Unexpected achievement selection')
    for index, name in cpp_awards.items():
        matches = [award for award in awards if award.attrib['name'] == name]
        check(len(matches) == 1, 'Missing/duplicate award ' + name)
        award = matches[0]
        check(int(award.attrib['designIndex']) == index == int(award.attrib['platformIndex']),
              'Wrong native achievement ID for ' + name)
        condition = award.find('Cumulative')
        check(condition.attrib['count'] == '10' and
              condition.find('Stat').attrib['name'] == expected_stats[name], 'Wrong award ' + name)
        report['achievements'].append({'name': name, 'index': index})

    if image:
        report['patterns'] = signatures(image)
    return report


def signatures(path):
    image = path.read_bytes()
    pe = struct.unpack_from('<I', image, 60)[0]
    count = struct.unpack_from('<H', image, pe + 6)[0]
    optional_size = struct.unpack_from('<H', image, pe + 20)[0]
    base = struct.unpack_from('<Q', image, pe + 24 + 24)[0]
    text, rva = None, None
    for i in range(count):
        at = pe + 24 + optional_size + i * 40
        if image[at:at + 8].rstrip(b'\0') == b'.text':
            _, rva, size, raw = struct.unpack_from('<4I', image, at + 8)
            text = image[raw:raw + size]
    check(text is not None, 'Missing .text')
    expected = {
        'GAMEPLAY_UPDATE': 0x1032940, 'LOCAL_PLAYER_CONTEXT_CALL': 0x6AD9A9,
        'HAS_ACCESS_ID': 0x1344570, 'REWARD_SESSION_STATE': 0xFC719D,
        'REWARD_IS_MULTIPLAYER': 0x2379D0, 'REWARD_PLAYER_PROGRESSION': 0xE413F9,
        'NOTORIETY_PERKS_REFRESH': 0x1403E70, 'NOTORIETY_PERK_ELIGIBILITY': 0x1403F18,
        'EXECUTE_REWARD_LIST': 0x1427300, 'PLAYER_AWARDS_SERVICE': 0x12AFB4B,
        'AWARD_ACHIEVEMENT': 0x12954A0, 'TRACKING_STAT': 0xB01360,
        'REWARD_NODE_STATE': 0x115B632, 'PROGRESSION_TREE_CLEAR': 0x1197290,
        'NOTORIETY_UI_BAR': 0x14306CA, 'NOTORIETY_UI_DETAIL': 0x12D61CC,
    }
    report = {}
    source = (ROOT / 'src/game/addresses.hpp').read_text()
    for block in source.split('{.name')[1:]:
        block = block.split('},')[0]
        name = re.search(r'=\s*"([^"]+)"', block).group(1)
        if name not in expected:
            continue
        pattern = re.search(r'\.bytes\s*=\s*((?:"[^"]+"\s*)+)', block).group(1)
        tokens = ' '.join(re.findall(r'"([^"]+)"', pattern)).split()
        expression = b''.join(b'.' if '?' in token else re.escape(bytes([int(token, 16)]))
                              for token in tokens)
        matches = [match.start() for match in re.finditer(expression, text, re.S)]
        check(len(matches) == 1, name + ': signature must match exactly once')
        offset = re.search(r'\.offset\s*=\s*(\w+)', block)
        address = matches[0] + rva + (int(offset.group(1), 0) if offset else 0)
        if re.search(r'\.follow_call\s*=\s*true', block):
            check(text[address - rva] == 0xe8, name + ': expected direct call')
            address += 5 + struct.unpack_from('<i', text, address - rva + 1)[0]
        check(address == expected[name], name + ': unexpected RVA')
        report[name] = hex(address)
    check(report.keys() == expected.keys(), 'Missing production signature')
    # Independently resolve the four live singleton slots used by the hook.
    for name, adjustment, target in [
        ('REWARD_SESSION_STATE', 0, 0x3B5EA20),
        ('REWARD_PLAYER_PROGRESSION', 0, 0x3BDB8E0),
        ('PLAYER_AWARDS_SERVICE', 0, 0x3BDBA70),
        ('TRACKING_STAT', 15, 0x3B8F7E8),
    ]:
        at = expected[name] + adjustment
        displacement = struct.unpack_from('<i', text, at - rva + 3)[0]
        check(at + 7 + displacement == target, name + ': incorrect singleton RIP target')
    report['image_base'] = hex(base)
    # Native CNomadDbObjectNamed reflection: LEA RDX,"hidKey", then
    # LEA R8D,[R9+18h] with R9 zero. +08h is hidSingleObject instead.
    # This independently validates the runtime header used by the UI fixture.
    name_load = 0x449316 - rva
    check(text[name_load:name_load + 3] == bytes.fromhex('48 8D 15'),
          'Missing native hidKey name registration')
    displacement = struct.unpack_from('<i', text, name_load + 3)[0]
    check(0x449316 + 7 + displacement == 0x2EAB778,
          'Registration no longer references hidKey')
    check(text[0x44931D - rva:0x449321 - rva] == bytes.fromhex('45 8D 41 18'),
          'CNomadDbObjectNamed hidKey offset is no longer +18h')
    report['named_object_hidKey_offset'] = '0x18'
    return report


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('data_dir', type=Path)
    parser.add_argument('--image', type=Path)
    args = parser.parse_args()
    print(json.dumps(inspect(args.data_dir, args.image), indent=2))
