import time
from klib import Bad
STATE = 'wificmd'
BUDGET = 240


def test(t):
    """the saved networks came from another computer (a restore): a network can still be joined"""
    m = t.m
    m.type('wifi connect kurono-hwsim-wpa2 >/tmp/o; k cat /tmp/o\n')
    time.sleep(6)
    m.type('kurono-hwsim-psk\n')
    m.expect(r'@@[^\n]*Connected to kurono-hwsim-wpa2', 90, 'the first join')
    time.sleep(15)              # saved to disk
    m = t.cold(serial='anotherdisk7', nonic=True)     # the same files on another disk
    m.expect(r'ring-3 terminal start', 120, 'no terminal after the restart')
    m.expect(r'\[wifistore\] saved networks belong', 5, 'the store was not taken for a foreign one')
    time.sleep(12)
    m.type('k(){ "$@" 2>&1|sed s/^/@@/ >/dev/kmsg; echo @@end >/dev/kmsg; }\n')
    m.type('wifi connect kurono-hwsim-wpa2 >/tmp/o; k cat /tmp/o\n')
    time.sleep(8)
    m.type('kurono-hwsim-psk\n')
    m.expect(r'@@[^\n]*Connected to kurono-hwsim-wpa2', 90, 'the join after the restore')
