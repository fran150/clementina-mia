/**
 * Firmware Version
 * The release tag the firmware was built from, or "dev", and its commit
 */

#ifndef VERSION_H
#define VERSION_H

// Such as "v0.1.0-alpha.4 (commit 5ea8a3c)" or "dev (commit 5ea8a3c with local
// changes)": generated at build time by scripts/generate_version_data.cmake.
// The release workflow sets MIA_VERSION to the tag.
extern const char mia_version[];

#endif // VERSION_H
