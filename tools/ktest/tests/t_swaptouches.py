# tools/swap/touches.sh: which part a changed file belongs to. needs no virtual machine.
import os, subprocess
from klib import Bad

STATE = None
BUDGET = 60
TREE = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.realpath(__file__)))))

CASES = [
    ('src/apps/calculator.cpp', ['app calculator']),
    ('src/apps/editor/editor_dialog.inc', ['app texteditor']),
    ('src/apps/settings_mod_about.cpp', ['app settings']),
    ('src/apps/terminal_r3.cpp', ['app terminal']),
    ('src/apps/system_settings.cpp', ['kernel -']),
    ('src/ui/window_manager.cpp', ['kernel -']),
    ('src/kui/kui.h', ['kernel -']),
    ('src/Makefile', ['kernel -']),
    ('kld/tests/hwsim_init.c', ['driver hwsim']),
    ('kld/families/hwsim.manifest', ['kernel -']),
    ('README.md', ['nothing']),
]


def test(t):
    """the changed file decides: app, driver, kernel (also when unsure) or nothing"""
    wrong = []
    for path, want in CASES:
        out = subprocess.run(['bash', TREE + '/tools/swap/touches.sh', path], capture_output=True, text=True).stdout
        got = [' '.join(line.split()[:2]) for line in out.strip().split('\n')]
        if got != want:
            wrong.append('%s: %s, wanted %s' % (path, got, want))
    if wrong:
        raise Bad('; '.join(wrong))
