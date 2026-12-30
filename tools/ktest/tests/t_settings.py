from klib import Bad
STATE = 'desk'
BUDGET = 120
ALONE = {'display_kept'}      # under load the enter that keeps the mode came too late, two runs of two
WHOLE = (180, 40, 1100, 720)


def _open(t, page):
    """Settings on the page the search finds for a word"""
    m = t.m
    desk = m.region(*WHOLE)
    m.click(51, 485, 2)
    if not m.changed(WHOLE, desk, 4, 0.3):
        raise Bad('no Settings window')
    m.wait(r'never', 0.8)
    m.type(page)
    m.wait(r'never', 0.4)
    m.key('ret')
    m.wait(r'never', 0.6)
    return m


def display_goes_back(t):
    """a new resolution asks nobody (the kernel takes it back by itself), and after 15 s the old one is back"""
    m = _open(t, 'resolution')
    size = m.screen()[:2]
    mark = m.mark()
    m.key('ret')                       # the list of resolutions
    m.wait(r'never', 0.4)
    m.key('down')
    m.key('ret')
    m.expect(r'\[displays\] changed, waiting', 5, 'the change was not made', after=mark)
    if m.wait(r'\[admin\] prompt', 0.3, mark):
        raise Bad('the Settings app was asked for an administrator')
    m.wait(r'never', 1.0)
    if m.screen()[:2] == size:
        raise Bad('the screen kept its size')
    m.expect(r'\[displays\] went back', 18, 'nothing went back after 15 s', after=mark)
    m.wait(r'never', 1.0)
    if m.screen()[:2] != size:
        raise Bad('the old resolution is not back')


def display_kept(t):
    """enter keeps the new resolution, and nothing goes back"""
    m = _open(t, 'resolution')
    mark = m.mark()
    m.key('ret')
    m.wait(r'never', 0.4)
    m.key('down')
    m.key('ret')
    m.expect(r'\[displays\] changed, waiting', 5, 'not changed', after=mark)
    m.wait(r'never', 1.5)
    m.key('ret')
    m.expect(r'\[displays\] kept and saved', 4, 'enter did not keep it', after=mark)
    if m.wait(r'went back', 17, mark):
        raise Bad('it went back although it was kept')
    size = m.screen()[:2]
    m.wait(r'\[persist\] saved', 12, mark)
    m.wait(r'never', 4.0)
    n = t.cold()                       # and it is there again after a restart
    n.expect(r'\[displays\] restored the saved resolution', 60, 'the resolution was not restored after a restart')
    n.expect(r'\[GUIProcess\] online', 60, 'no desktop after the restart')
    n.wait(r'never', 3.0)
    if n.screen()[:2] != size:
        raise Bad('the restarted screen has another size')


def brightness_asks_nobody(t):
    """brightness changes without a prompt; t_admin_ask holds the ones that ask"""
    m = _open(t, 'brightness')
    mark = m.mark()
    for _ in range(3):
        m.key('left')
    m.expect(r'\[sett\] request display\.brightness took \d+ ms: ok', 5, 'brightness was not changed', after=mark)
    if m.wait(r'\[admin\] prompt', 1.5, mark):
        raise Bad('brightness asked for an administrator')


def vsync_asks_nobody(t):
    """vsync goes off and on without a prompt, and the switch shows it"""
    m = _open(t, 'sync with')
    m.wait(r'never', 0.6)
    page = (360, 100, 1200, 760)
    on = m.region(*page)
    for state in ('off', 'on'):
        mark = m.mark()
        before = m.region(*page)
        m.key('spc')
        m.expect(r'\[sett\] request display\.vsync took \d+ ms: ok', 5, 'vsync was not turned ' + state, after=mark)
        if m.wait(r'\[admin\] prompt', 1.5, mark):
            raise Bad('vsync asked for an administrator')
        if not m.changed(page, before, 3, 0.0005):
            raise Bad('the switch looks the same after turning vsync ' + state)


def ask_switch(t):
    """the switch for the questions asks once itself; no keeps it on, yes turns it off, on again is free"""
    m = _open(t, 'ask before')
    mark = m.mark()
    m.key('spc')
    m.expect(r'\[admin\] prompt: ', 5, 'turning the questions off did not ask', after=mark)
    m.wait(r'never', 1.8)              # the prompt takes no key in its first second
    m.key('esc', hold=0.05)
    m.expect(r'\[sett\] request askadmin\.set took \d+ ms: refused', 5, 'no is not taken as no', after=mark)
    m.wait(r'never', 0.8)
    mark = m.mark()
    m.key('spc')
    m.expect(r'\[admin\] prompt: ', 5, 'it did not ask again', after=mark)
    m.wait(r'never', 1.8)
    m.key('right', hold=0.07)
    m.key('ret', hold=1.8)             # held, not tapped
    m.expect(r'\[admin\] asking switched OFF', 5, 'not switched off', after=mark)
    m.wait(r'never', 1.5)
    mark = m.mark()
    m.key('spc')
    m.expect(r'\[sett\] request askadmin\.set took \d+ ms: ok', 5, 'not on again', after=mark)
    if m.wait(r'\[admin\] prompt', 1.0, mark):
        raise Bad('turning the questions on asked')


def picture(t):
    """a built-in picture is taken and shown in the sidebar"""
    m = _open(t, 'avatar')
    face = (136, 80, 182, 124)
    before = m.region(*face)
    mark = m.mark()
    m.key('right')                     # the first picture has the focus after enter
    m.key('ret')
    m.expect(r'\[sett\] request user\.picture took \d+ ms: ok', 5, 'the picture was not taken', after=mark)
    if not m.changed(face, before, 2, 0.1):
        raise Bad('the sidebar still shows the old picture')


def opened_field(t):
    """a field that a button opens has the keyboard: a password typed right away never lands in the search"""
    m = _open(t, 'change password')
    m.wait(r'never', 0.6)
    find = m.region(136, 144, 336, 172)
    page = m.region(560, 180, 1130, 700)
    m.key('ret')
    m.wait(r'never', 0.8)
    if not m.changed((560, 180, 1130, 700), page, 2, 0.1):
        raise Bad('the password fields did not open')
    m.type('abcdefgh')
    m.wait(r'never', 0.5)
    if m.changed((136, 144, 336, 172), find, 0.5, 0.2):
        raise Bad('the typed password is in the search')


def keys(t):
    """the arrow keys reach every page, down to About, and tab goes round"""
    m = _open(t, 'dns')
    m.key('esc')
    m.key('esc')
    mark = m.mark()
    for _ in range(20):
        m.key('down')
        m.wait(r'never', 0.12)
    m.expect(r'\[sett\] page 22 open', 3, 'the keys did not reach About', after=mark)
    side = (130, 180, 340, 720)
    a = m.region(*side)
    m.key('tab')
    m.key('tab')
    if m.changed(side, a, 0.5, 0.2):
        raise Bad('tab changed the whole sidebar')


TESTS = {'display_goes_back': display_goes_back, 'display_kept': display_kept, 'brightness_asks_nobody': brightness_asks_nobody,
         'vsync_asks_nobody': vsync_asks_nobody,
         'ask_switch': ask_switch,
         'picture': picture, 'opened_field': opened_field, 'keys': keys}
