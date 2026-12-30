#!/bin/sh
# abi_id.sh app|kld: a short hash of what a ring-3 program shares with the kernel. an app or driver
# built with another one is refused by `kos swap` (it needs the new kernel). comments and spacing
# do not change it.
cd "$(dirname "$0")/../../src" || exit 1
case "$1" in
  app) cat kui/kui_launch_proto.h system/settings_proto.h system/installer_proto.h ui/livewp_proto.h ;;
  kld) sed -n '/^enum KldOp/,/^}/p; /^ *enum KldOp/,/^ *}/p; /enum KldError/,/}/p' kernel/kld_broker.h; cat kernel/kld_dri_proto.h ;;
  *) echo "usage: abi_id.sh app|kld" >&2; exit 2 ;;
esac | sed 's|//.*||' | tr -d ' \t\r\n' | sha256sum | cut -c1-16
