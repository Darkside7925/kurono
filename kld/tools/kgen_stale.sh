#!/bin/bash
# delete a family's objects when its recorded config snapshot differs.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
KGEN=${KLD_KGEN:-"$ROOT/kld/build/kgen"}
CUR=$(cat "$KGEN/config.sha256")
for d in "$ROOT"/kld/build/*/; do
    [ -d "$d" ] || continue
    case "$(basename "$d")" in kgen|kgen-*) continue ;; esac
    # a family with its own snapshot is checked only against that one.
    fam=$(basename "$d")
    if [ -n "${KLD_CONFIG_OVERLAY:-}" ]; then
        # KLD_DRIVER is the build dir (build/btusb), KLD_FAMILY the snapshot
        # name (bluetooth); a group's snapshot is shared, the dirs are not.
        [ "$fam" = "${KLD_DRIVER:-${KLD_FAMILY:-}}" ] || continue
    else
        [ -f "$ROOT/kld/config/$fam.config" ] && continue
    fi
    [ -f "$d/config.sha256" ] || continue
    old=$(cat "$d/config.sha256")
    if [ "$old" != "$CUR" ]; then
        # a dir built against an overlay snapshot (a group family) belongs to
        # that snapshot, not to this one: only the run that owns the snapshot
        # may rebuild it. otherwise building any shared-config family would
        # delete every group family's objects.
        if [ -z "${KLD_CONFIG_OVERLAY:-}" ]; then
            keep=0
            for s in "$ROOT"/kld/build/kgen-*/config.sha256; do
                [ -f "$s" ] && [ "$(cat "$s")" = "$old" ] && { keep=1; break; }
            done
            [ "$keep" = 1 ] && continue
        fi
        echo "[kgen] config changed, rebuilding $fam"
        rm -rf "$d"
    fi
done
# end
