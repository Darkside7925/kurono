import importlib.util, os
_s = importlib.util.spec_from_file_location('tg', os.path.dirname(__file__) + '/t_tonegaps.py')
_m = importlib.util.module_from_spec(_s)
_s.loader.exec_module(_m)
_play = _m._play
STATE, WAV, BUDGET = 'fftone_old', True, 70
ALONE = True      # judges speed or timing: runs when nothing else does


def test(t):
    """the same with the client's own buffer size: counts the breaks, never BAD for them"""
    _play(t, False)
