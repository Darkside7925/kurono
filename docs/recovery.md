# Recovery toolbox

Open the terminal and type `recovery`. It lists every disk and partition with its file system, and the 23 rescue tools that come with Kurono. They are statically linked, about 11 MB together.

| Tool | For |
| --- | --- |
| `ntfsfix`, `ntfsinfo`, `ntfsls`, `ntfscat`, `ntfsclone`, `ntfsundelete`, `ntfsresize`, `ntfslabel`, `ntfscluster`, `ntfscmp`, `mkntfs` | Windows drives (ntfs-3g 2022.10.3) |
| `e2fsck`, `debugfs`, `dumpe2fs`, `tune2fs`, `resize2fs` | ext2, ext3 and ext4 (e2fsprogs 1.47.2) |
| `fsck.fat`, `fatlabel` | FAT and EFI system partitions (dosfstools 4.2) |
| `testdisk`, `photorec` | lost partitions and file carving (TestDisk 7.2) |
| `chntpw`, `reged` | offline Windows accounts and registry |
| `busybox` | everything else |

`ntfsfix` marks the volume dirty on purpose, so Windows runs chkdsk on its next boot. `testdisk` and `photorec` are built without ncurses and run in their scripted `/cmd` mode.

## Building the tools

They are built from Debian's source packages:

```bash
sh notes/build_rtools.sh          # musl-static tools -> /root/rt/out
cd /root/rt/out && tar --format=ustar -cf <repo>/src/userprogs/recovery_tools.tar *
cd <repo>/src && KURONO_KERNEL_BASE=0x14000000 make iso
```
