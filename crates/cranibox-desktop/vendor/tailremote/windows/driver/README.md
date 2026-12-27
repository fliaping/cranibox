# MttVDD for Windows x64

This directory contains the unmodified [26.12.3 driver-only archive](https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/download/26.12.3/VirtualDisplayDriver-x64.Driver.Only.zip) and the upstream [MIT license](https://github.com/VirtualDrivers/Virtual-Display-Driver/blob/26.12.3/LICENSE).

SHA-256 of `MttVDD-26.12.3-x64.zip` is `9238068c6288e05445381e7bfb111d71e1a554d44f5f9293d5156d181c83c066`.

CraniBox embeds the archive in its Windows x64 executable. The local tray action verifies the pinned digest and DLL and catalog signatures before requesting administrator approval. The elevated installer repeats verification. Windows may retrieve certificate chain data. The remote desktop endpoint cannot install the driver.

Run `cranibox.exe --cranibox-check-vdd` to verify the embedded archive without installation. Exit code zero means verification succeeded. This check does not establish that the adapter is enabled or can create a display.
