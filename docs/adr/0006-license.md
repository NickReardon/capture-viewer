# 0006: Project license

- **Status:** Accepted
- **Date:** 2026-12-22

## Context

The repository is public but had no license, so it was "all rights reserved" by default and nobody else could reuse or contribute to it. FFmpeg is an LGPL build (see 0002), so it does not dictate the project's license. SDL3 (zlib), cimgui (MIT), cJSON (MIT) and the FSR 1 headers (MIT) are permissive.

## Decision

License the project's own code under the MIT license, in `LICENSE` at the repository root. Third-party code keeps its own license.

## Alternatives considered

- **Apache 2.0** - also permissive, with an explicit patent grant, but longer and with more notice requirements.
- **GPL 3.0** - would require anyone distributing a modified version to share their source.
- **No license** - keeps all rights reserved, so outside contributions and reuse stay blocked.

## Consequences

- Anyone may use, modify and sell the code, including in closed-source products, as long as the copyright and license notice stays with it. Linking FFmpeg into a closed-source product has conditions (0002).
- FFmpeg must stay an LGPL build (0002). A GPL build of FFmpeg would put distributed binaries under the GPL.
- Releases must carry the notices of the third-party libraries they ship (#81).
