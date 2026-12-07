# third_party/hidapi

Vendored C sources of [hidapi](https://github.com/libusb/hidapi), as bundled
in [sstallion/go-hid](https://github.com/sstallion/go-hid) **v0.14.1**
(BSD-2-clause, © 2023 Steven Stallion — see LICENSE).

Copied verbatim on 2026-12-05 from the Go module cache:
`$(go env GOMODCACHE)/github.com/sstallion/go-hid@v0.14.1/` — all 15 files
(`hidapi.h`, `hid_darwin.c`, `hidapi_darwin.h`, `hid_linux.c`,
`hid_windows.c`, `hid_libusb.c`, `hidapi_libusb.h`, `hidapi_hidpi.h`,
`hidapi_hidsdi.h`, `hidapi_cfgmgr32.h`, `hidapi_winapi.h`,
`hidapi_hidclass.h`, `hidapi_descriptor_reconstruct.{c,h}`) plus LICENSE.

Why vendored instead of fetched: it pins the exact sources, so every platform
build is reproducible. The makefile compiles one backend per platform:
`hid_darwin.c`, `hid_windows.c` or `hid_linux.c` (which needs libudev).

Do not edit these files; refresh by re-copying from a newer go-hid release.