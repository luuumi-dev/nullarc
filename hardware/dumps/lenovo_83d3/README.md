# Lenovo IdeaPad Pro 5 83D3

Selected hardware captures for Radeon 780M driver development. The Linux and ACPI snapshots were collected in December 2026. These files describe one laptop and may differ across BIOS revisions.

- **acpi/** contains disassembled DSDT and 25 SSDTs plus six checksum-verified topology and timer tables. The DSL files are for inspection. Do not load them as OpenCore overrides.
- **gpu/** contains AMD IP discovery, ATOM table offsets, firmware versions and hashes. Firmware candidates on disk may differ from the files loaded at runtime.
- **display/** contains the internal panel EDID. Both blocks pass checksum validation. The numeric serial is zero and there is no serial descriptor.
- **pci/** and **cpu/** document the device topology, GPU resources and CPUID leaves. Processor serial leaf 3 is excluded.
- **audio/** and **touchpad/** include codec details and the ELAN06FA HID report descriptor.
- **power/** records elapsed time and battery readings with the panel off.

The public selection excludes MSDM, SLIC, VFCT, ROM images, raw logs, boot configuration and complete firmware archives. ACPI interface UUIDs and vendor, model and subsystem IDs are retained for driver matching.

Run `shasum -a 256 -c SHA256SUMS` here to check the published data files.
