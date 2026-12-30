import re
from klib import Bad
STATE = 'kvfs'
BUDGET = 30


def test(t):
    """deletes and writes on ram files keep what they must keep (the boot self-test, kurono.kvfstest=1)"""
    t.m.expect(r'\[kvfstest\] done', 30, 'the self-test did not finish')
    text = t.m.text()
    bad = re.findall(r'\[kvfstest\] ([^\r\n]*): FAILED', text)
    if bad:
        raise Bad('; '.join(bad))
    notrun = re.findall(r'\[kvfstest\] ([^\r\n]*NOT RUN[^\r\n]*)', text)
    if notrun:
        raise Bad('; '.join(notrun))
    if '[kvfstest] a3 fat32 write over a file that is there: ok' not in text:
        raise Bad('the FAT32 part did not run: ' + ' | '.join(re.findall(r'\[kvfstest\][^\r\n]*', text)[-5:]))
