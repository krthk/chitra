# Third-party notices

Chitra itself is under the [MIT license](LICENSE). It includes the work below.

## Qt

Chitra uses the [Qt 6](https://www.qt.io/) libraries under the GNU Lesser General
Public License version 3 (LGPLv3). The application uses shared Qt libraries supplied
by the operating system, including Qt Core, Gui, Network, Qml, Quick, Quick
Controls 2, DBus and Concurrent; video playback loads Qt Multimedia on demand.
Qt Test and Quick Test are used only by the test suite.

Qt is copyright The Qt Company Ltd. and other contributors. Copies of
[LGPLv3](https://spdx.org/licenses/LGPL-3.0-only.html) and
[GPLv3](https://spdx.org/licenses/GPL-3.0-only.html) accompany
installed Chitra binaries. In an installed package these files are alongside this
notice in `share/licenses/chitra`.

You may replace Qt with a modified, interface-compatible shared library and
reverse engineer the combined work to debug those modifications. Qt source is
available from [Qt's source archives](https://download.qt.io/archive/qt/) and your
distribution's source packages. Chitra does not modify or bundle Qt itself.

## libheif

Zoomed HEIC region decoding compiles against `libheif` headers (`<libheif/heif.h>`)
and dynamically loads the distribution's `libheif.so.1` shared library at runtime
when first needed. `libheif` is licensed under the GNU Lesser General Public License
version 3 or later (LGPL-3.0-or-later). Chitra does not modify or bundle `libheif`;
you may replace the system `libheif` shared library with an interface-compatible
version and debug those modifications.

## toml++

`config.toml` is read with [toml++](https://github.com/marzer/tomlplusplus) 3, compiled
into the `chitra` program from its headers. Its license:

```text
MIT License

Copyright (c) Mark Gillard <mark.gillard@outlook.com.au>

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```

## Distribution & Python dependencies

Image-format and multimedia plugins, codecs, SQLite and their dependencies are
provided separately by the distribution under their respective licenses. Python
dependencies for `chitra-sync`, including [pyicloud](https://github.com/timlaing/pyicloud)
(MIT), retain their license files in their installed `.dist-info` metadata. Prebuilt
Arch packages (`.pkg.tar.zst`) bundle the locked Python virtual environment under
`/usr/lib/chitra/sync/.venv`, which includes third-party PyPI packages under MIT,
Apache-2.0 (`requests`, `tzdata`, `cryptography`), BSD-2-Clause (`fido2`),
BSD-3-Clause (`cryptography`, `protobuf`, `idna`, `pycparser`, `secretstorage`),
MPL-2.0 (`certifi`), and PSF-2.0 (`typing-extensions`). Redistributors who bundle
additional libraries must preserve their notices and meet their source-distribution
requirements.

## GeoNames

City and town names and positions in the offline map (`share/basemap/world.cbm`,
built into the `chitra` program) come from the `cities500` dataset by
[GeoNames](https://www.geonames.org/), licensed under
[Creative Commons Attribution 4.0](https://creativecommons.org/licenses/by/4.0/).

Changes: neighborhoods, abandoned places and those already in Natural Earth were removed, and the rest converted to
Chitra's map format with `tools/basemap/build_basemap.py`.

Other names of cities (`share/places/world.cpl`, also built into the program) come from
GeoNames' `alternateNamesV2` and `cities15000` datasets, under the same licence. Changes:
only English names and abbreviations were kept, a few were added, and they were converted
with `tools/places/build_places.py`.

## Natural Earth

Coastlines, borders, roads, relief and other map data, the country and state outlines
(`share/regions/world.crg`, built with `tools/regions/build_regions.py`), and the outlines of
parks, islands, lakes and coasts (`share/places/world.cpl`), come from
[Natural Earth](https://www.naturalearthdata.com/), which is in the public domain.

## Sample library

The photos, Live Photos and video in the demo's sample library (`share/chitra/demo`,
opened by `chitra --demo`) are dedicated to the public domain under
[CC0 1.0](https://creativecommons.org/publicdomain/zero/1.0/). Their sources and authors
are listed in `share/chitra/demo/manifest.json`. Chitra added synthetic camera details
(EXIF) to the photos; their places and dates are illustrative.

## Omarchy app templates

Chitra started from files in the Omarchy app templates (Omacut, Monologue and the
other Omarchy apps).

Copyright (c) David Heinemeier Hansson

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
