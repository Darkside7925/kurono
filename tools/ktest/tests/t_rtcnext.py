import importlib.util, os
_s = importlib.util.spec_from_file_location('rtc', os.path.dirname(__file__) + '/t_rtc.py')
_m = importlib.util.module_from_spec(_s)
_s.loader.exec_module(_m)
STATE, BUDGET = 'ffnrtc', 60
test = _m.test
