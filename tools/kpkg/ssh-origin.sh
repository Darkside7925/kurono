#!/bin/bash
# ssh-origin.sh - ssh to the package origin as root with the deploy key (the key file is root-owned, mode 600, hence sudo).
# For publish.sh:  RSYNC_E=$PWD/tools/kpkg/ssh-origin.sh KPKG_DEPLOY_CONFIRM=owner-approved tools/kpkg/publish.sh --dest root@kurono.satorut.com:/var/www/html/packages/
# The key itself is never read, copied or printed by anything in this tree.
exec sudo ssh -i "$HOME/denji/ssh-key-2026-03-09 (2).key" -o StrictHostKeyChecking=accept-new "$@"
