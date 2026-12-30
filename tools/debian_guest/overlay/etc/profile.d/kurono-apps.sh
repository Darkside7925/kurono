# gtk has no accessibility bus here: without these two every gtk program warns and waits for it
export NO_AT_BRIDGE=1 GTK_A11Y=none
[ -n "$LANG" ] || export LANG=C.UTF-8
