// New-version check for the launcher. Release builds carry their version and the address of a small JSON file
// listing the releases (BOTS_VERSION, BOTS_UPDATE_URL: CMake cache variables the release CI sets); other builds have
// neither and never check. The launcher fetches the file in the background when it opens (unless the check_updates
// setting is off) and, when a newer version is out, offers to open its download page in the browser.
//
// The file is JSON (update_logic.h reads it): "latest" and "page" at the top, and per version the packages with their
// size and SHA-256, which "Update now" (update_install.h) downloads, and an Ed25519 signature over them that must
// verify against the key compiled into this build:
//   {"latest": "0.4.0", "page": "https://.../", "versions": [{"version": "0.4.0", "signature": "<128 hex>", "downloads": {...}}]}
#pragma once

#include <string>

#include "update_logic.h"

namespace bots::setup {

// This build's version ("0.4.0"), or "dev".
const char* AppVersion();

// The git commit this build was made from (short hash), or "unknown". Logged at startup.
const char* AppCommit();

// True when RecompLauncher started this copy, and so installs its updates (update_logic.h: ManagedByRecompLauncher).
bool UpdatesManagedElsewhere();

// True when this build knows where to look (a release build; the address must be https) and nothing else updates it.
bool UpdateCheckAvailable();

// True when this build carries the update signing key (BOTS_UPDATE_PUBKEY, packaging/update-pubkey.txt). Without it no
// release counts as signed, so "Update now" never shows and only "Download it" does.
bool SelfUpdateKeyConfigured();

// Fetches and reads the releases file. Blocks for up to a few seconds; run it off the UI thread. `renderer` is the
// player's `renderer` setting ("new" or "pre1"; anything else is reported as "new"), sent with the version and platform.
UpdateInfo FetchUpdateInfo(const std::string& renderer = "");

// Opens an http(s) address in the default browser.
void OpenInBrowser(const std::string& url);

// Opens a folder in the system's file browser (Explorer, Finder, or what xdg-open picks). `path` is UTF-8 and must
// be an existing folder; anything else does nothing. Never waits for the file browser.
void OpenFolder(const std::string& path);

}  // namespace bots::setup
