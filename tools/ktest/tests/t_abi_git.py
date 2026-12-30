from klib import Bad
STATE = 'term'
BUDGET = 40
SH = ("rm -rf g; mkdir g; cd g; git init -q r; cd r; git config user.name t; git config user.email t@t; "
      "for i in 1 2 3 4 5 6; do echo $i > f$i; git add .; git commit -qm c$i; done; "
      "git gc -q; echo log $(git log --oneline | wc -l) files $(ls | wc -l) $(git status --short | wc -l); "
      "x=0; for i in $(seq 40); do y=$(echo $i | tr 0-9 0-9 | cat); x=$((x+y)); done; echo sum $x; echo done")


def test(t):
    """git (init, commit, gc, log through a pipe) and bash with many short pipelines"""
    m = t.m
    m.type("cd /tmp; k bash -c '%s'\n" % SH)
    r = m.expect(r'@@log (\d+) files (\d+) (\d+)', 60, 'git printed no log')
    if r.groups() != ('6', '6', '0'):
        raise Bad('git: %s commits, %s files, %s changes' % r.groups())
    m.expect(r'@@sum 820', 40, 'bash: the sum over 40 pipelines is wrong or missing')
