# darkmodelib source snapshot

- Upstream: https://github.com/ozone10/win32-darkmodelib
- Revision: `25298e8a92ed0fac8e17b3e6878df5bbd7a5d699`
- Original `include/` and `src/` files are unchanged.
- The source snapshot is included in the repository so `git archive` source packages contain the static library's source without a separate submodule checkout.
- License notices: `LICENSE.md`, `LICENSE-MIT.md`, and `docs/LICENSE-win32-darkmode.md`.

`winusb/src/DriverSetup_PX4/darkmodelib.vcxproj` builds the Unicode static library with C++20, static CRT, no INI configuration, and the upstream Windows heap configuration (`_DARKMODELIB_CUSTOM_MEM=0x002`).
