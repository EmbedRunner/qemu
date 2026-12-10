# i.MX6Q SATA reset firmware

This freestanding ARM image runs from the emulated i.MX6Q reset vector. It initializes the AHCI/PHY interface, reads a raw SATA disk, selects the root slot from a CRC-protected FAT environment, and validates and loads the selected slot's kernel and DTB. The `boot` build sets the actual SATA root and 1 GiB RAM description, stops the AHCI command engine, and enters the kernel in ARM SVC mode. Format and scope limits are documented in `docs/research/imx6q-disk-boot-contract.md` in the EmbedRunner product checkout.

The standalone harness uses the repository's patched QEMU build and runs every case with a new overlay and a read-only synthetic backing disk. Build the ROMs with Clang and LLD:

```sh
mkdir -p build/imx6q-disk
firmware/imx6q-disk/build.sh build/imx6q-disk/boot-sector.bin
firmware/imx6q-disk/build.sh build/imx6q-disk/load.bin load
firmware/imx6q-disk/build.sh build/imx6q-disk/boot.bin boot
python3 tests/embedrunner/imx6-sata/boot-sector.py
python3 tests/embedrunner/imx6-sata/boot-artifacts.py --firmware build/imx6q-disk/load.bin
python3 tests/embedrunner/imx6-sata/boot-artifacts.py --firmware build/imx6q-disk/boot.bin --handoff-negative
```

The reset ROM reads a known sector for the first harness. The `load` build stops after loading and validating the two artifacts so the harness can inspect guest RAM. The handoff harness uses the `boot` build to reject nonbootable inputs before it branches to Linux. Both harness runs also feed malformed FAT, ext, environment and DTB media, each of which must end in a specific `DGL DISK ERROR` diagnostic; the product disk boot contract lists them.

The public Linux harness uses an unchanged pinned Debian ARM zImage. Its SATA
and ext4 drivers are modules, so the test disk carries an initramfs after the
zImage and declares its physical range in the fixture DTB. The extra padding
leaves room for the zImage to relocate and decompress. Only the
`linux-fixture` ROM build accepts this specific initramfs range.

Prepare the guest assets with `device-tests/linux-sata/build-image.sh` in the
EmbedRunner product checkout. Set `EMRUN_PRODUCT_DIR` to that checkout when
running the tests from this QEMU tree.

```sh
firmware/imx6q-disk/build.sh build/imx6q-disk/linux-fixture.bin linux-fixture
python3 tests/embedrunner/imx6-sata/boot-linux-fixture.py --firmware build/imx6q-disk/linux-fixture.bin
```

A standalone ROM invocation is separate from the EmbedRunner disk-path configuration. The latter also needs the integrated machine, validated storage attachment and normal-init evidence.
