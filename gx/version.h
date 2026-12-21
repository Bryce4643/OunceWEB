/*
 * The version of Chromium NX: what the launcher shows and compares with the
 * releases on GitHub (gx/launcher/update.c), the NRO's own (build-nx.sh), and
 * the release's tag (scripts/release.py makes v<version>). Three numbers,
 * major.minor.patch: patch for fixes, minor for what is new.
 */
#ifndef GX_VERSION
#define GX_VERSION "0.2.0"
#endif
/* OunceWEB's own version: what its menu and launcher show and its releases
 * are named by. GX_VERSION stays Chromium NX's, whose release has the image. */
#ifndef OUNCEWEB_VERSION
#define OUNCEWEB_VERSION "1.0.1"
#endif
