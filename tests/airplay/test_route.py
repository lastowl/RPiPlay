"""Exercise the actual log filters against a temporary log on the test host."""
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import route


class RouteChecks(unittest.TestCase):
    def test_control_headers_are_not_logged(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp)/'receiver.log'
            log.write_text('DACP-ID: private\nActive-Remote: private\n'
                           'SETUP remote headers present=1\nSETUP remote headers present=0\n'
                           '[music] event destination present=1 private\n'
                           '[music] command=1 sent=1 private\nEVENT reply status: 200 private\n'
                           '[realtime] player state=2 private\n[realtime] digital silence=0 state=2 private\n'
                           '[dacp] matched sender private\n[dacp] command=1 status=204 private\n')
            def ssh(tv, command):
                return subprocess.check_output(['sh','-c',command],text=True).strip()
            with patch.object(route,'LOG',str(log)), patch.object(route.run,'ssh',ssh):
                _, rows = route.events(None, 0)
                self.assertEqual(rows, ['DACP header presence — SETUP remote headers present=1',
                                        'DACP header presence — SETUP remote headers present=0',
                                        'AirPlay 2 remote destination — [music] event destination present=1',
                                        'TV music control — [music] command=1 sent=1',
                                        'event channel reply — EVENT reply status: 200',
                                        'real-time sender state — [realtime] player state=2',
                                        'real-time silence — [realtime] digital silence=0 state=2',
                                        'DACP service — [dacp] matched sender',
                                        'DACP reply — [dacp] command=1 status=204'])

    def test_session_boundaries(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp)/'receiver.log'
            def ssh(tv, command):
                return subprocess.check_output(['sh','-c',command],text=True).strip()
            with patch.object(route,'LOG',str(log)), patch.object(route.run,'ssh',ssh):
                log.write_text('Request: PUT /photo\n')
                offset = route.cursor(None)
                with log.open('a') as f:
                    f.write('[webos-video] launching URL player: https://example.invalid/private\n'
                            '[webos-app] +3 ms: playing\n'
                            'FCUP response (command): id=2 status=408 url=private\n'
                            'FCUP reply id=3 status=200 bytes=2713 private\n'
                            '[webos-stats] 3s: video 0 frames, queued 0 B\n'
                            '[webos-stats] 3s: video 45 frames, queued 4 B\n')
                offset,rows = route.events(None,offset)
                self.assertEqual([x.split(' — ')[0] for x in rows],
                                 ['direct URL launch','player started','sender resource reply',
                                  'sender resource reply','mirror frames'])
                self.assertEqual(rows[3], 'sender resource reply — FCUP reply id=3 status=200 bytes=2713')
                self.assertNotIn('private', str(rows))
                self.assertEqual(route.events(None,offset),(offset,[]))
                with log.open('a') as f:
                    f.write('Perch WebM header ready, seconds=76 videoMs=101 audioMs=111 headerMs=184 private\n'
                            'Perch player vp9 offset=21.25\n'
                            'Perch reuse decoder from=23.6 target=24.25\n'
                            'Perch seek target=3.000 landed=3.198 elapsedMs=777\n')
                offset,rows = route.events(None,offset)
                self.assertEqual([x.split(' — ')[0] for x in rows],
                                 ['VP9 mux timing','VP9 source load','VP9 decoder reuse','VP9 seek'])
                self.assertNotIn('private',str(rows))
                log.write_text('[webos-app] +8 ms: photo 1 800x1200 fit 720x1080 in 1920x1080\n')
                offset, rows = route.events(None,offset)
                self.assertEqual((offset,rows),(1,['photo display — ms: photo 1 800x1200 fit 720x1080']))

                with log.open('a') as f:
                    f.write('[buffered] timing=PTP peer=1 ptp=1 private\n'
                            'SETUP stream type = 103\n'
                            '[buffered] format=4194304 spf=1024 ptp=1\n'
                            '[buffered] waiting for anchor written=0 dropped=0 flushes=0\n'
                            '[buffered] playing written=1024 dropped=0 flushes=0\n'
                            'SETUP stream type = 96\naudio sr=44100\n'
                            '[realtime] first PCM write 352 frames\n'
                            '[realtime] packets=100 invalid=0 written=35200 dropped=0 flushes=1\n'
                            '[realtime] pressure_writes=4 pending_drops=0 full_drops=0 partial_drops=0\n')
                _, rows = route.events(None,offset)
                self.assertEqual([x.split(' — ')[0] for x in rows],
                                 ['timing negotiation', 'buffered audio request', 'buffered format',
                                  'buffered output', 'buffered output', 'real-time audio request',
                                  'audio parameter', 'real-time output', 'real-time totals', 'queue pressure'])
                self.assertNotIn('private', str(rows))
