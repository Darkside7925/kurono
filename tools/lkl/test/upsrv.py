# upsrv.py PORT: the lkl test file server. GET serves LKL_SERVE, POST /up/NAME[.gz.b64] saves to LKL_UP.
# tiny http server: GET files from serve/, POST /up/NAME saves the body to upload/NAME
import http.server, os, sys
SERVE=os.environ.get("LKL_SERVE","/mnt/sda4/kw/lkl/serve"); UP=os.environ.get("LKL_UP","/mnt/sda4/kw/lkl/upload")
class H(http.server.SimpleHTTPRequestHandler):
    def __init__(s,*a,**k): super().__init__(*a,directory=SERVE,**k)
    def do_POST(s):
        n=os.path.basename(s.path); l=int(s.headers.get('Content-Length','0'))
        d=b''
        while len(d)<l:
            c=s.rfile.read(min(1<<20,l-len(d)))
            if not c: break
            d+=c
        if n.endswith('.gz.b64'):
            import base64,gzip
            d=gzip.decompress(base64.b64decode(d)); n=n[:-7]
        open(os.path.join(UP,n),'wb').write(d)
        s.send_response(200); s.end_headers(); s.wfile.write(b'ok\n')
http.server.ThreadingHTTPServer(('0.0.0.0',int(sys.argv[1])),H).serve_forever()
