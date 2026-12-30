# the host side: send 6 bytes and a fin at once, then read what the guest still writes
import socket, sys
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", 0)); s.listen(4)
open(sys.argv[1], "w").write(str(s.getsockname()[1]))
while True:
    c, _ = s.accept(); c.settimeout(20)
    c.sendall(b"hello\n"); c.shutdown(socket.SHUT_WR)
    got = b""
    try:
        while True:
            d = c.recv(4096)
            if not d: break
            got += d
        end = "eof"
    except OSError as e: end = type(e).__name__
    open(sys.argv[2], "a").write("%r %s\n" % (got, end)); c.close()
