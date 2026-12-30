# Printing runtime pack (PRINTRT.TAR)

Kurono's own print service (`kprintd`) prints text and pdf to printers that take
pdf, jpeg or pwg raster directly. Two things need Alpine packages unpacked on
the Kurono partition:

- `libcups` and gtk's cups print backend, so Firefox and other Linux programs
  see and use Kurono's printers.
- `pdftoppm`, so a pdf can be sent to a printer that only takes raster.

Both live in one optional pack file, `PRINTRT.TAR` (about 39 MB), unpacked to
`/system/lib/print` the first time a job needs it.

## Build it

Every package is pinned by sha256 in `printrt.lock`. Building needs network once
(Alpine v3.23); the downloaded packages stay in `tools/printing/.cache/`, so a
later rebuild is offline.

    tools/printing/mk_printrt.sh

This writes `tools/printing/PRINTRT.TAR`. Then `make pack` copies it to
`build/pack/PRINTRT.TAR`, and copy that to the root of the KURONO partition with
the other pack files. If the file is present when the installer kernel
(`kurono.elf`) is built, the installer also links it and writes it onto a new
KURONO partition, so a fresh install has printing with no download.

`make` and the installer never download it themselves; without the file
printing to printers that take the sent format still works, and a pdf job for a
raster-only printer fails saying the runtime is missing.

To update the pinned versions (network; rewrites `printrt.lock`):

    tools/printing/mk_printrt.sh --lock

To write the pack somewhere else:

    tools/printing/mk_printrt.sh build/pack/PRINTRT.TAR
