// regmap core objects only: a container has no debugfs.
//
// linux/regmap's internal.h exposes struct regmap's debugfs fields and the
// regmap_debugfs_* hooks under CONFIG_DEBUG_FS. The pinned config has DEBUG_FS=y
// so the generic build would drag fs/debugfs and fs/seq_file in for a debug
// feature the container cannot expose. Undefining the macro for the regmap
// translation units only gives the static-inline no-op hooks and drops the
// seq_file code in regcache-rbtree.c. Every regmap TU sees the same undef, so
// struct regmap's layout stays consistent; no other file sees internal.h.
//
// this is a build-time ABI choice, not a source patch.
#undef CONFIG_DEBUG_FS
