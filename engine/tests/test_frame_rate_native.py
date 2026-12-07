from paths import ROOT
import re
import struct
import sys
import unittest
import xml.etree.ElementTree as ET

import patches as P

BASE = 0x400000
EFFECT_SECOND_STEP = 0x4D27C4C
EASES = ((0x4D25E68, 0.1), (0x4D25E94, 1 / 30))
STATUS_SECOND = (0x1CBC511, bytes.fromhex('f3e3a903'))
GAME_STEPS = (0x4C88688, 0x4CADC08, 0x4CADD28, 0x4D27720, 0x4D28418)
MOMENTUM = 0x4D0B5B0
PER_SECOND = (0x4D02F10, 0x4D02F70, 0x4D25840)
PER_SECOND_LANES = {0x4D02F10: 4, 0x4D02F70: 4, 0x4D25840: 1}
FRAME_TIME_LOADS = {0x4D26334: ('kept', 0.8), 0x4D26338: ('kept', 1.2), 0x4D25940: ('amount', -1 / 30),
                    0x4D280AC: ('amount', 0.05), 0x4D280C0: ('amount', -0.05), 0x4D2979C: ('amount', 1 / 60),
                    0x4D26440: ('rate', 30.0), 0x4D26478: ('rate', 30.0), 0x4D275E8: ('rate', 30.0)}
CHARACTER_STEP = (0x1CBDB42, bytes.fromhex('c5fa1083e0000000c5fa11857cffffff'))
CLAMPED_STEP = (0x2418E3D, bytes.fromhex('c5fa108364020000c5fa5f4318c5fa5d0512d59002c5fa1145c8c5fa5c05a91a3403'))
SLOT_EASE = (0x2418E9E, bytes.fromhex('c5fa59055a316a01c5fa58055a1a3403c5fa1105521a3403'))
EASE_WEIGHT = 0x3ABC000


def f32(v):
    return struct.pack('<f', v)


def i32(v):
    return struct.pack('<i', v)


class Image:
    def __init__(self, eboot):
        self.eboot, self.bytes = eboot, {}

    def put(self, at, data):
        for i, b in enumerate(data):
            self.bytes[at + i] = b

    def get(self, at, n):
        return bytes(self.bytes.get(at + i, self.eboot.read(at + i, 1)[0]) for i in range(n))


def lists():
    root = ET.parse(ROOT / 'patches/Bloodborne.xml').getroot()
    return {m.get('Name'): [(int(l.get('Address'), 16), bytes.fromhex(l.get('Value').replace('0x', '')))
                            for l in m.iter('Line')] for m in root.iter('Metadata')}


def sites():
    text = (ROOT / 'gpu/shim/engine/frame_rate_sites.inc').read_text(encoding='utf-8')
    return [(int(m.group(1), 16) + BASE, m.group(2)) for m in re.finditer(r'\{0x([0-9a-f]+), SiteKind::(\w+),', text)]


def values(r):
    cap = 16000 if r <= 60 else 10000 if r <= 90 else 8000 if r <= 120 else 6500
    step = f32(1 / r)
    return {'Step': step, 'ContextStep': step, 'TargetStep': step, 'FrameModeTime': step, 'GameStep': f32(1 / 30),
            'HighStep': f32(1 / r if r > 60 else 1 / 30),
            'CountSixth': i32(max(5, int(r / 6))), 'CountThird': i32(max(10, int(r / 3))), 'Three': f32(3 / r),
            'NegThree': f32(-3 / r), 'EaseDistance': f32(1 - 0.9 ** (30 / r)),
            'EaseChase': f32(1 - (1 - 1 / 30) ** (30 / r)), 'KeptShare': f32(struct.unpack('<f', f32(0.95))[0] ** (30 / r)),
            'PerSecond': f32(r), 'RemoteRate': f32(r),
            'WallBlocked': f32(struct.unpack('<f', f32(0.8))[0] ** (30 / r)),
            'WallFree': f32(struct.unpack('<f', f32(1.2))[0] ** (30 / r)), 'AiGcTick': f32(-1 / 30 * 30 / r),
            'FadeIn': f32(0.05 * 30 / r), 'FadeOut': f32(-0.05 * 30 / r), 'YebisFrame': f32(1 / 60 * 30 / r),
            'WaitSleep': i32(int(990000 / r)), 'LimiterCap': i32(cap)}


class NativeFrameRateTests(unittest.TestCase):
    def setUp(self):
        elf = ROOT / 'out/eboot.elf'
        if not elf.is_file():
            self.skipTest('no prepared eboot.elf')
        sys.path.insert(0, str(ROOT / 'tools/re'))
        from game_patches import Eboot
        self.eboot = Eboot(elf)
        self.lists = lists()

    def start_writes(self, fps):
        names = ['90 FPS++', 'Sprint Fix (High FPS)'] if fps > 60 else ['60 FPS++']
        writes = [(a, d) for n in names for a, d in self.lists[n]]
        if fps in P.SCALED_FPS.values():
            scaled = P.scaled_rate_values(fps)
            writes = [(a, scaled.get(a, f32(1 / fps) if d == f32(1 / 60) and a != EFFECT_SECOND_STEP else d))
                      for a, d in writes]
        image = Image(self.eboot)
        for a, d in writes:
            image.put(a, d)
        for at, weight in EASES:
            image.put(at, f32(1 - (1 - weight) ** (30 / fps)))
        image.put(*STATUS_SECOND)
        return image

    def engine_writes(self, fps):
        names = ['90 FPS++', 'Sprint Fix (High FPS)'] if fps > 60 else ['60 FPS++', 'Sprint Fix (High FPS)']
        image = Image(self.eboot)
        for n in names:
            for a, d in self.lists[n]:
                image.put(a, d)
        image.put(*STATUS_SECOND)
        table = values(float(fps))
        for at, kind in sites():
            image.put(at, table[kind])
        if image.get(CHARACTER_STEP[0], 6) == bytes.fromhex('c7857cffffff'):
            image.put(*CHARACTER_STEP)
        return image

    def deliberate(self):
        return {CHARACTER_STEP[0] + i for i in range(len(CHARACTER_STEP[1]))} | {
            at + i for at in GAME_STEPS for i in range(4)} | {MOMENTUM + i for i in range(16)} | {
            at + i for at in PER_SECOND for i in range(4 * PER_SECOND_LANES[at])} | {at + i for at in FRAME_TIME_LOADS for i in range(4)}

    def test_the_engine_writes_what_the_start_wrote_at_the_rates_both_had(self):
        for fps in (60, 120, 144):
            start, engine = self.start_writes(fps), self.engine_writes(fps)
            touched = sorted(set(start.bytes) | set(engine.bytes))
            wall = {a + i for a, d in self.lists['Sprint Fix (High FPS)'] for i in range(len(d))} if fps <= 60 else set()
            differ = [hex(a) for a in touched
                      if a not in wall and a not in self.deliberate() and start.get(a, 1) != engine.get(a, 1)]
            self.assertEqual(differ, [], f'{fps} FPS')

    def test_data_durations_keep_the_games_thirtieth(self):
        for fps in (60, 120, 144):
            for at in GAME_STEPS:
                self.assertEqual(self.engine_writes(fps).get(at, 4), f32(1 / 30), f'{at:#x} at {fps} FPS')

    def test_momentum_hitbox_speed_and_targeting_ring_follow_the_rate(self):
        for fps in (60, 120, 144):
            engine = self.engine_writes(fps)
            for lane in range(4):
                kept = struct.unpack('<f', engine.get(MOMENTUM + 4 * lane, 4))[0]
                self.assertAlmostEqual(kept ** (fps / 30), 0.95, places=5, msg=f'momentum lane {lane} at {fps} FPS')
            for at in PER_SECOND:
                for lane in range(PER_SECOND_LANES[at]):
                    self.assertEqual(engine.get(at + 4 * lane, 4), f32(fps), f'{at:#x} lane {lane} at {fps} FPS')

    def test_bbhost_frame_time_loads_follow_the_rate(self):
        for fps in (60, 120, 144, 240):
            engine = self.engine_writes(fps)
            for at, (kind, was) in FRAME_TIME_LOADS.items():
                self.assertEqual(self.eboot.read(at, 4), f32(was), f'{at:#x} in the eboot')
                now = struct.unpack('<f', engine.get(at, 4))[0]
                over_30 = now ** (fps / 30) if kind == 'kept' else now * fps / 30 if kind == 'amount' else now
                want = was if kind != 'rate' else fps
                self.assertAlmostEqual(over_30, want, delta=abs(want) * 1e-4, msg=f'{at:#x} at {fps} FPS')

    def test_the_character_step_reads_the_frame_time_at_every_rate(self):
        for fps in (60, 120, 144):
            self.assertEqual(self.engine_writes(fps).get(CHARACTER_STEP[0], 16), CHARACTER_STEP[1], f'{fps} FPS')

    def test_the_engine_measures_wall_speed_at_60(self):
        engine = self.engine_writes(60)
        for a, d in self.lists['Sprint Fix (High FPS)']:
            self.assertEqual(engine.get(a, len(d)), d)

    def test_the_frame_time_slot_holds_the_eased_clamped_step(self):
        for name in ('60 FPS++', '90 FPS++', 'Uncap FPS++'):
            image = Image(self.eboot)
            for a, d in self.lists[name]:
                image.put(a, d)
            self.assertEqual(image.get(CLAMPED_STEP[0], len(CLAMPED_STEP[1])), CLAMPED_STEP[1], name)
            self.assertEqual(image.get(SLOT_EASE[0], len(SLOT_EASE[1])), SLOT_EASE[1], name)
            self.assertAlmostEqual(struct.unpack('<f', image.get(EASE_WEIGHT, 4))[0], 0.15, places=6, msg=name)


if __name__ == '__main__':
    unittest.main()
