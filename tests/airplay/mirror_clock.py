"""iPhone-only clock fixture. Relay only the TV monotonic clock, never its control port."""
import argparse
import http.client
import http.server
import ipaddress
import plistlib
from pathlib import Path
import socket
import subprocess
import time

import run

SERVICE='/media/developer/apps/usr/palm/services/com.rpiplay.airplay.service'
SSH=['ssh','-oBatchMode=yes','-oStrictHostKeyChecking=yes','-oConnectTimeout=5',
     '-oHostKeyAlgorithms=+ssh-rsa','-oPubkeyAcceptedAlgorithms=+ssh-rsa']


def check_offer(tv,profile):
    """Ensure a hardware run tests its requested mode even on an older build."""
    conn=http.client.HTTPConnection(tv,7000,timeout=4)
    try:
        conn.request('GET','/info')
        response=conn.getresponse()
        if response.status!=200:
            raise RuntimeError(f'Cannot read display offer: {response.status}')
        info=plistlib.loads(response.read())
    finally:
        conn.close()
    display=info['displays'][0]
    actual=(display['width'],display['height'],display['maxFPS'],
            bool(info['features'] & (1<<42)),display.get('overscanned'))
    width={'hd30':1920,'hd60':1920,'qhd60':2560,'wide59':3200,'wide60':3200,'mid60':3072,'fit60':3168}.get(profile,3840)
    expected=(width,width*9//16,30 if profile=='uhd30' else 60,
              profile in ('hevc60','hevc51','qhd60','full60','full42','wide60','wide59','mid60','fit60'),profile not in ('full60','full42','wide60','wide59','mid60','fit60'))
    if actual!=expected:
        raise RuntimeError(f'Profile {profile} requires {expected}, LG offered {actual}')
    print('Verified width, height, max FPS, multi-codec, overscan:',actual)


def serve(tv,phone,profile,listen_port):
    with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as route:
        route.connect((tv,7001))
        host=route.getsockname()[0]
    run.require_idle(tv,host)
    with socket.socket() as temp:
        temp.bind(('127.0.0.1',0))
        port=temp.getsockname()[1]
    page=(run.ROOT/'webos-build/app/clock.html').read_bytes()
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self,*args):
            pass

        def do_GET(self):
            if self.client_address[0]!=phone:
                return self.send_error(404)
            path=self.path.split('?')[0]
            if path=='/':
                body=page
                print('Clock opened')
            elif path=='/time':
                c=http.client.HTTPConnection('127.0.0.1',port,timeout=3)
                try:
                    c.request('GET','/time')
                    body=c.getresponse().read(24)
                    if not body.isdigit():
                        return self.send_error(503)
                finally:
                    c.close()
            else:
                return self.send_error(404)
            self.send_response(200)
            self.send_header('Content-Type','text/html' if path=='/' else 'text/plain')
            self.send_header('Cache-Control','no-store')
            self.send_header('Content-Length',str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    with http.server.ThreadingHTTPServer((host,listen_port),Handler) as httpd:
        probe=SERVICE+'/mirror-test'
        run.ssh(tv,f'set -Ce; umask 077; echo {profile} >{probe}')
        try:
            check_offer(tv,profile)
            tunnel=subprocess.Popen(SSH+['-oExitOnForwardFailure=yes','-N','-L',
                f'127.0.0.1:{port}:127.0.0.1:7737','root@'+tv])
            try:
                time.sleep(1)
                c=http.client.HTTPConnection('127.0.0.1',port,timeout=4)
                c.request('GET','/time')
                assert c.getresponse().read(24).isdigit(), 'TV clock unavailable'
                c.close()
                print(f'Open http://{host}:{httpd.server_port}/ on iPhone',profile)
                httpd.timeout=1
                deadline=time.monotonic()+1100
                while time.monotonic()<deadline and tunnel.poll() is None:
                    httpd.handle_request()
            finally:
                tunnel.terminate()
                tunnel.wait(timeout=5)
        finally:
            run.ssh(tv,f'if [ "$(cat {probe})" = {profile} ]; then rm -f {probe}; fi')


if __name__=='__main__':
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument('tv',type=ipaddress.IPv4Address)
    cli.add_argument('phone',type=ipaddress.IPv4Address)
    cli.add_argument('profile',choices=['hd30','hd60','uhd60','uhd30','hevc60','hevc51','qhd60','full60','full42','wide60','wide59','mid60','fit60'],
                     help='full42, hevc51 and wide59 preserve the full60, hevc60 and wide60 offers')
    cli.add_argument('--port',type=int,default=0)
    args=cli.parse_args()
    try:
        serve(str(args.tv),str(args.phone),args.profile,args.port)
    except KeyboardInterrupt:
        pass
