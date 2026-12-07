# third_party/yaml-cpp

Vendored C++ sources of [yaml-cpp](https://github.com/jbeder/yaml-cpp)
**v0.9.0** (MIT license, © 2008-2015 Jesse Beder — see LICENSE), copied
verbatim from the GitHub source archive
(`yaml-cpp-yaml-cpp-0.9.0.tar.gz`) on 2026-12-06: `include/yaml-cpp/` and
`src/` in full (52 translation units), plus LICENSE.

Why vendored instead of fetched: it pins the exact sources, so every platform
build is reproducible. The makefile compiles them without our warning flags.

Build integration: `third_party/yaml-cpp/include` goes on the include path
(`-Ithird_party/yaml-cpp/include`), and all `src/*.cpp` compile into the
consumers.