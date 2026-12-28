#!/usr/bin/env python3
"""Replay the proposed EL029F3WRA profile using the real BG22 EPD engine."""
import json
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'panels/tools'))
import pdlib as P


class TestSolumProfile(unittest.TestCase):
    def test_full_native_geometry_planes_and_otp(self):
        doc = json.loads((ROOT / 'panels/profiles/solum-el029f3wra-bwr.json').read_text())
        blob = b''.join(P.frame(int(p['number']), int(p['id']), bytes.fromhex(p['body'][2:]))
                        for p in doc['length_prefixed_packets'])
        code, trace = P.replay(blob, 'full', 'bg22', [168, 384])
        self.assertEqual(code, 0)
        commands = []
        for line in trace:
            if line.startswith('C '):
                commands.append([int(line.split()[1], 16), ''])
            elif line.startswith('D '):
                commands[-1][1] += line.split()[1]
        self.assertIn([0x01, '7f0100'], commands)
        self.assertIn([0x44, '0115'], commands)
        self.assertIn([0x45, '00007f01'], commands)
        self.assertIn([0x21, '0000'], commands)
        self.assertEqual([x[0] for x in commands if x[0] in (0x24, 0x26)], [0x24, 0x26])
        self.assertEqual(sum(x.startswith('I ') for x in trace), 2)
        self.assertEqual(commands[-2:], [[0x22, 'f7'], [0x20, '']])
        self.assertEqual(trace.count('C 12 1'), 1)  # no reset after loading RAM
        self.assertFalse({0x03, 0x04, 0x2C, 0x32} & {x[0] for x in commands})
        code, trace = P.replay(blob, 'sleep', 'bg22', [168, 384])
        self.assertEqual((code, trace), (0, ['C 10 1', 'D 03 1']))


class TestSolumPreset(unittest.TestCase):
    def test_composed_preset_matches_the_hardware_profile(self):
        # The profile's packets record the settings exercised on the physical board.
        sys.path.insert(0, str(ROOT / 'presets/tools'))
        import gen_simple_config as G
        import odcfg
        sources = G.load_sources()
        board = sources['boards']['solum-el029f3wra-bg22']
        display = sources['displays']['solum-el029f3wra-bwr-168x384']
        power = sources['power']['solum-el029f3wra-default']
        views, _ = G.DriveSources().views(display['drive'])
        got = G.compose(board, display, power, G.drive_for(board, views))
        profile = json.loads((ROOT / 'panels/profiles/solum-el029f3wra-bwr.json').read_text())
        for packet in profile['packets']:
            pid = int(packet['id'])
            fields = {k: int(v, 0) for k, v in packet['fields'].items()}
            self.assertEqual([b for i, b in got if i == pid], [odcfg.encode(pid, fields)], hex(pid))
        want = [(int(p['id']), bytes.fromhex(p['body'][2:]))
                for p in profile['length_prefixed_packets']]
        self.assertEqual([(i, b) for i, b in got if i >= 0x80], want)
        self.assertEqual(board['connector_pins'], display['connector_pins'])
        self.assertTrue(set(board['connector_pins']).isdisjoint(
            sources['boards']['solum-newton-lite-r23-01']['connector_pins']))
        self.assertEqual(board['display']['transmission_modes'], 8)  # tested raw direct-write path
        self.assertEqual(board['led'][0]['led_1_r'], 0x25)
        self.assertEqual(board['led'][0]['led_2_g'], 0x26)
        self.assertEqual(board['led'][0]['led_3_b'], 0x27)
        self.assertEqual(board['binary_inputs'][0]['input_pin_1'], 0x11)
        self.assertEqual(board['binary_inputs'][0]['input_pin_2'], 0x05)


if __name__ == '__main__':
    unittest.main()
