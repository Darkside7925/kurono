import re, time
from klib import Bad
STATE = 'wificmd'
BUDGET = 240
PSK = 'kurono-hwsim-psk'      # the simulated router's, no secret


def test(t):
    """wifi connect and nmcli join a network from the terminal, and the password is nowhere to be read"""
    m = t.m
    mark = m.mark()
    m.type('wifi connect kurono-hwsim-wpa2 >/tmp/o; echo st=$? >>/tmp/o; k cat /tmp/o\n')
    time.sleep(6)
    m.type(PSK + '\n')
    m.expect(r'@@[^\n]*Connected to kurono-hwsim-wpa2', 90, 'wifi connect with the password asked for', after=mark)
    m.expect(r'@@[^\n]*st=0', 10, 'its exit code', after=mark)
    mark = m.mark()
    m.type('wifi disconnect; sleep 2; wifi connect kurono-hwsim-wpa2 >/tmp/o; k cat /tmp/o\n')
    m.expect(r'@@[^\n]*Connected to kurono-hwsim-wpa2', 90, 'a saved network without a password', after=mark)
    mark = m.mark()
    m.type('wifi disconnect; sleep 2; (nmcli device wifi connect kurono-hwsim-wpa2 password %s >/tmp/o &) ; sleep 1; '
           'cat /proc/[0-9]*/cmdline | tr "\\0" " " >/tmp/ps; sleep 40; k cat /tmp/o; grep -c hwsim-psk /tmp/ps >/tmp/c; k cat /tmp/c\n' % PSK)
    m.expect(r'@@[^\n]*Connected to kurono-hwsim-wpa2', 90, 'nmcli device wifi connect', after=mark)
    seen = m.expect(r'@@ *(\d+)\s', 15, 'the process list', after=mark)
    t.note += ' in the process list %s times' % seen.group(1)
    if PSK in m.text().replace(' ', ''):
        raise Bad('the password is in the kernel log')
    if seen.group(1) != '0':
        raise Bad('the password is in the process list')
