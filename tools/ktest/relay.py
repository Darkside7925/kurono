#!/usr/bin/env python3
# relay.py PORT [LOG] : one connection of the guest (stdin/stdout, slirp guestfwd) to the test pages on this PC.
# nothing but the server's own bytes may go to stdout or stderr: slirp hands both to the guest.
import os, sys, socket, select
s = socket.create_connection(('127.0.0.1', int(sys.argv[1])))
ends = [0, s]
said = set()


def say(way, b):
    """the first line of each direction, into the machine's own file"""
    if way not in said and len(sys.argv) > 2:
        said.add(way)
        with open(sys.argv[2], 'a') as f:
            f.write('%s %s\n' % (way, b.split(b'\r\n')[0][:120].decode('latin1')))


while ends:
    for r in select.select(ends, [], [])[0]:
        b = os.read(0, 65536) if r == 0 else s.recv(65536)
        if not b:
            if r == 0:
                s.shutdown(socket.SHUT_WR)
                ends.remove(0)
                continue
            sys.exit(0)
        say('guest' if r == 0 else 'server', b)
        if r == 0:
            s.sendall(b)
        else:
            while b:
                b = b[os.write(1, b):]
