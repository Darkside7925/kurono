from klib import Bad
STATE = 'desk'
BUDGET = 8
WHOLE = (180, 40, 1100, 720)


def files(t):
    """Files opens from its icon and goes into a folder"""
    m = t.m
    desk = m.region(*WHOLE)
    m.click(51, 185, 2)
    if not m.changed(WHOLE, desk, 4, 0.3):
        raise Bad('no Files window')
    m.wait(r'never', 0.6)
    path = (335, 195, 700, 212)
    before = m.region(*path)
    m.click(242, 270)
    if not m.changed(path, before, 3):
        raise Bad('a click on Documents did not change the path')


def settings_pages(t):
    """Settings opens, five pages show their own content, a page scrolls"""
    m = t.m
    desk = m.region(*WHOLE)
    m.click(51, 485, 2)
    if not m.changed(WHOLE, desk, 4, 0.3):
        raise Bad('no Settings window')
    m.wait(r'never', 0.8)
    body = (420, 70, 1100, 720)
    for name, y in (('Display', 271), ('Sound', 301), ('Appearance', 433), ('Storage', 697), ('Network', 199)):
        before = m.region(*body)
        m.click(200, y)
        if not m.changed(body, before, 2):
            raise Bad('the %s page did not show' % name)
    m.wait(r'never', 0.4)
    before = m.region(*body)
    m.move(750, 400)
    m.scroll(True, 6)
    if not m.changed(body, before, 2):
        raise Bad('the Network page did not scroll')


TESTS = {'files': files, 'settings_pages': settings_pages}
