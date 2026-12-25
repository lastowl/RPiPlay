import unittest
from unittest.mock import patch

import buffered_offer as probe


class OfferTests(unittest.TestCase):
    def test_ap1_single_feature_word(self):
        txt = b'features=0x5A7FFEF7'
        info = dict(name='LG', features=0x1E5A7FFFF7, audioFormats=[],
                    txtAirPlay=bytes([len(txt)]) + txt)
        with patch.object(probe.http.client, 'HTTPConnection') as client:
            response = client.return_value.getresponse.return_value
            response.status = 200
            response.read.return_value = probe.plistlib.dumps(info)
            self.assertEqual(probe.read_offer('tv'), ('LG', (info['features'], 0x5A7FFEF7, [])))

    def test_same_features_different_receivers(self):
        value = (probe.BITS, probe.BITS, [0xfc0000])
        with patch.object(probe, 'read_offer', side_effect=[
                ('installed', value), ('LG Music Test', value)]) as read, patch('time.sleep'):
            self.assertEqual(probe.wait_offer('tv', 'LG Music Test'), value)
            self.assertEqual(read.call_count, 2)
        self.assertEqual(probe.expected_offer(value, True), value)

    def test_baseline_and_inconsistent_offers(self):
        both = probe.BITS | 4
        self.assertEqual(probe.expected_offer((4, 4, []), False), (both, both, [0xc00000]))
        for value in [(4, both, []), (both, both, []), (4, 4, [1])]:
            with self.assertRaises(RuntimeError):
                probe.expected_offer(value, True)

    def test_buffered_alac_trial(self):
        installed = (probe.BITS, probe.BITS, [0xfc0000])
        self.assertEqual(probe.expected_offer(installed, False, alac_only=True),
                         (probe.BITS, probe.BITS, [0x3c0000]))
        self.assertEqual(probe.expected_offer(installed, True), installed)
        alac = '[buffered] format=262144 spf=352 ptp=1'
        aac = '[buffered] format=4194304 spf=1024 ptp=1'
        playing = '[buffered] playing written=352 dropped=0 flushes=0'
        def writes(*lines):
            return list(probe.buffered_writes('\n'.join(lines)))
        self.assertEqual(writes(alac, playing, playing), [1 << 18])
        self.assertEqual(writes(alac, aac, playing), [1 << 22])
        self.assertEqual(writes(alac, playing.replace('352', '0')), [])
        for sep in ('SETUP stream type = 96', '[buffered] teardown matched=1',
                    '[buffered] stopped written=0'):
            self.assertEqual(writes(alac, sep, playing), [])

    def test_version_comparison(self):
        import plistlib
        fields = [b'features=0x4,0x300', b'srcvers=377.25.06']
        info = dict(name='LG Music Test', sourceVersion='377.25.06',
                    features=probe.BITS | 4, audioFormats=[],
                    txtAirPlay=b''.join(bytes([len(f)])+f for f in fields))
        with patch('http.client.HTTPConnection') as connection:
            response = connection.return_value.getresponse.return_value
            response.status = 200
            response.read.return_value = plistlib.dumps(info)
            self.assertEqual(probe.read_offer('tv','377.25.06')[0], 'LG Music Test')
            with self.assertRaises(RuntimeError):
                probe.read_offer('tv','220.68')
            info['sourceVersion'] = '220.68'
            response.read.return_value = plistlib.dumps(info)
            for version in ('220.68', '377.25.06'):
                with self.assertRaises(RuntimeError):
                    probe.read_offer('tv',version)

    def test_extended_peer_evidence(self):
        original = (probe.BITS, probe.BITS, [0xfc0000])
        extended = probe.BITS | (1 << 52)
        self.assertEqual(probe.expected_offer(original,True,peersx=True),
                         (extended,extended,[0xfc0000]))
        accepted = '[buffered] SETPEERSX extra=0'
        with patch('builtins.print'):
            probe.check_extended_peers(accepted)
        for bad in ('',accepted.replace('SETPEERSX','SETPEERS'),
                    accepted+'\n[buffered] SETPEERSX ignored bytes=32'):
            with self.assertRaises(RuntimeError):
                probe.check_extended_peers(bad)

    def test_tv_route_kind(self):
        import quicktime
        with patch('quicktime.osa', return_value='01') as osa, self.assertRaises(RuntimeError):
            quicktime.group_trial(123,'Downstairs',peer_kind='TV')
        self.assertEqual(osa.call_args.args[-1],'TV')
        with self.assertRaises(ValueError):
            quicktime.group_trial(123,'Downstairs',peer_kind='Speaker')

    def test_mac_peer_join_and_leave(self):
        for method in ('SETPEERS','SETPEERSX'):
            extended = method == 'SETPEERSX'
            start = f'[buffered] {method} extra=0'
            joined = f'[buffered] {method} extra=1'
            with patch('builtins.print'):
                probe.check_group_changes('\n'.join([start,joined,start]),extended)
            for lines in [[start],[joined],[start,joined],[joined,start,f'[buffered] {method} ignored bytes=4']]:
                with self.assertRaises(RuntimeError):
                    probe.check_group_changes('\n'.join(lines),extended)
            with self.assertRaises(RuntimeError):
                probe.check_group_changes('\n'.join([joined,start]),not extended)

    def test_group_output_requires_overlap(self):
        setup = 'SETUP stream type = 103'
        join = '[buffered] SETPEERS extra=1'
        leave = '[buffered] SETPEERS extra=0'
        write = '[buffered] playing written=1024 dropped=0 flushes=0'
        with patch('builtins.print'):
            probe.check_group_output('\n'.join([setup,join,write,leave]),False)
        for lines in ([join,write], [setup,write,join], [setup,join,leave,write],
                      [setup,join,'[buffered] teardown matched=1',write],
                      [setup,join,write.replace('1024','0')]):
            with self.assertRaises(RuntimeError):
                probe.check_group_output('\n'.join(lines),False)

    def test_live_holdover_join_and_leave(self):
        lines = ['SETUP stream type = 103','[buffered] SETPEERSX extra=1',
                 '[buffered] clock holdover written=541552 dropped=2 flushes=0',
                 '[buffered] clock reacquired translated=1 gap_ms=297 written=557938',
                 '[buffered] SETPEERSX extra=0',
                 '[buffered] clock holdover written=1262448 dropped=2 flushes=0',
                 '[buffered] clock reacquired translated=0 gap_ms=296 written=1274736']
        self.assertEqual(list(probe.holdover_writes('\n'.join(lines))),[(True,297,16386),(False,296,12288)])
        for change in ('[buffered] flush: pause', '[buffered] accepted SETRATEANCHORTIME',
                       '[buffered] SETPEERSX extra=0','[buffered] teardown matched=1'):
            self.assertFalse(list(probe.holdover_writes('\n'.join(lines[:3]+[change,lines[3]]))))

    def test_same_anchor_group_recovery(self):
        trial = ['SETUP stream type = 103', '[buffered] SETPEERSX extra=1',
                 '[buffered] flush: clock unavailable written=644167 dropped=111853 flushes=1',
                 '[buffered] clock reacquired translated=1']
        stop = '[buffered] stopped written=1799539 dropped=158207 flushes=1'
        self.assertEqual(probe.grouped_recovery_frames('\n'.join(trial+[stop])),1155372)
        held = trial[:2] + ['[buffered] clock holdover written=640000 dropped=2 flushes=0',
                            '[buffered] clock reacquired translated=1 gap_ms=206 written=650000']
        self.assertEqual(probe.grouped_recovery_frames('\n'.join(held+[stop])),1149539)
        for event in ('[buffered] accepted SETRATEANCHORTIME','[buffered] accepted FLUSHBUFFERED',
                      '[buffered] SETPEERSX extra=0','SETUP stream type = 103','[buffered] timing=PTP peer=1 ptp=1'):
            self.assertEqual(probe.grouped_recovery_frames('\n'.join(trial+[event,stop])),0)

    def test_external_group_result(self):
        setup = 'SETUP stream type = 103'
        peer = '[buffered] SETPEERSX extra=1'
        write = '[buffered] playing written=12 dropped=0 flushes=0'
        def result(*lines):
            return probe.external_group_result('\n'.join(lines))
        self.assertIn('No audio', result())
        self.assertIn('without a confirmed', result(setup,write))
        self.assertIn('Continuous playback', result(setup,write,peer))
        self.assertIn('Continuous playback', result(peer,setup,'[buffered] stopped',setup,write))
        self.assertIn('with a peer present', result(peer,setup,write))

    def test_external_trace_requires_observation_window(self):
        with self.assertRaisesRegex(ValueError, '--relock'):
            probe.exercise('tv',None,60,True,relock=True)
        with self.assertRaisesRegex(ValueError, '--seconds'):
            probe.exercise('tv',None,0,True,trace=True)
        with self.assertRaisesRegex(ValueError, '--mac-peer|grouped Mac'):
            probe.exercise('tv',None,60,True,trace=True,bridge=True)

    def test_mac_group_input(self):
        with self.assertRaises(ValueError):
            probe.exercise('tv',None,0,True,version_test=True,mac=True,bridge=True)
        for mac,version,name in [(False,True,'Speaker'),(True,False,'Speaker'),
                                 (True,True,'LG Music Test'), (True,True,'')]:
            with self.assertRaises(ValueError):
                probe.exercise('tv',None,0,True,version_test=version,mac=mac,mac_peer=name)

    def test_group_picker(self):
        import quicktime
        responses = ['missing-peer','selected-lg','00','selected-peer','connecting','11','11','released','10']
        with patch('quicktime.osa',side_effect=responses) as osa, patch('time.sleep'), patch('builtins.print'):
            quicktime.group_trial(123,'Speaker (2)')
            self.assertEqual([c.args[3] for c in osa.call_args_list],
                             ['first','first','second','second','inspect','inspect','inspect','release','inspect'])
            self.assertTrue(all(c.args[1:3]==('123','Speaker (2)') for c in osa.call_args_list))
        # Don't undo or change another session's selection.
        for state in ['01','10','11']:
            with patch('quicktime.osa',return_value=state) as osa, self.assertRaises(RuntimeError):
                quicktime.group_trial(123,'Speaker')
            self.assertEqual(osa.call_count,1)
        # Single-selection pickers must never count as two receivers.
        responses = ['selected-lg','selected-peer'] + ['01']*12 + ['released','10']
        with patch('quicktime.osa',side_effect=responses) as osa, patch('time.sleep'), patch('builtins.print'):
            with self.assertRaisesRegex(RuntimeError,'expected 11'):
                quicktime.group_trial(123,'Speaker')
            self.assertEqual(osa.call_args_list[-1].args[3],'release')

    def test_peer_first(self):
        import quicktime
        with self.assertRaises(ValueError):
            probe.exercise('tv',None,0,True,version_test=True,mac=True,peer_first=True)
        responses = ['selected-peer','01','selected-lg','11','11','released','10']
        with patch('quicktime.osa',side_effect=responses) as osa, patch('time.sleep'), patch('builtins.print'):
            quicktime.group_trial(123,'Living Room',peer_first=True)
            self.assertEqual([c.args[3] for c in osa.call_args_list],
                             ['peer-first','inspect','lg-second','inspect','inspect','release','inspect'])
            self.assertTrue(all(c.args[4]=='Apple TV' for c in osa.call_args_list))
        with patch('quicktime.osa',side_effect=['selected-peer','01','00','released']) as osa, patch('time.sleep'), patch('builtins.print'):
            with self.assertRaisesRegex(RuntimeError,'lg-second'):
                quicktime.group_trial(123,'Living Room',peer_first=True)
            self.assertEqual(osa.call_args.args[3],'release')
        with patch('quicktime.osa',return_value='01') as osa, patch('builtins.print'), self.assertRaises(RuntimeError):
            quicktime.group_trial(123,'Living Room',peer_first=True)
        self.assertEqual(osa.call_count,1)

    def test_both_routes_lost(self):
        import quicktime
        responses = ['selected-lg','selected-peer','11','00','released']
        with patch('quicktime.osa',side_effect=responses) as osa, patch('time.sleep'), patch('builtins.print'):
            with self.assertRaisesRegex(RuntimeError,'inspect: 00'):
                quicktime.group_trial(123,'Living Room')
            self.assertEqual(osa.call_args.args[3], 'release')

    def test_mac_clock_evidence(self):
        ntp = '[buffered] timing=NTP peer=0 ptp=0'
        ptp = '[buffered] timing=PTP peer=1 ptp=1'
        lock = 'ptp: clock locked, samples=3'
        with patch('builtins.print') as report:
            probe.check_mac_timing(ntp, False)
            probe.check_mac_timing(ptp+'\n'+lock, True)
            self.assertEqual(report.call_args.args[-1], 'unverified')
            probe.check_mac_timing(ptp+'\n'+lock+'\nSETUP stream type = 103\n'
                                   '[buffered] playing written=352 dropped=0 flushes=0', True)
            self.assertEqual(report.call_args.args[-1], 'observed')
        for incomplete in ('', ntp, ptp, lock, ntp+'\n'+lock, ptp+'\n'+ptp+'\n'+lock):
            with self.assertRaises(RuntimeError):
                probe.check_mac_timing(incomplete, True)
