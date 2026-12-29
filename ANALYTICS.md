# Privacy and analytics

**Short version:** Skullburglar counts how many people use it and which versions, systems and renderers they use. It does not know who you are, and it never sends anything about how you play.

This page is the one place we keep that information. The launcher shows it (Updates, "What the update check sends") and so does skullburglar.stz.sh.

## What the launcher sends

When the launcher opens, it asks skullburglar.stz.sh for the list of releases (`version.json`) to see whether a newer version is out. That request carries three small values in its address:

<!-- update-check-fields -->
| Field | What it is | Example |
|---|---|---|
| `v` | The version of Skullburglar you are running | `1.19.0` |
| `p` | Your system: `windows`, `macos`, `linux_appimage` or `linux_tar` (builds that can't update themselves send just the operating system) | `windows` |
| `r` | Your renderer setting: `new` or `pre1` (anything else is sent as `new`) | `new` |
<!-- /update-check-fields -->

- **Nothing else is added to the address:** no install ID, no account, no machine name, no file names and no saved settings. Two launches from the same computer look unrelated to us.
- **The standard request headers:** like any web request, it names the program that sent it (the `User-Agent` header). On every system that is the single word `Skullburglar`, with no version and nothing about your computer. Our counting code reads it only to tell the launcher from a web browser, and doesn't store it. It sends no cookies and no referrer.
- **Your address:** like any web request, it reaches Cloudflare, which serves the site, from your internet address, so Cloudflare necessarily sees it. Our counting code never reads or stores it. It keeps only the country Cloudflare works out from it.
- **Update now:** if you press it, the launcher downloads the new package from skullburglar.stz.sh. The site counts that download (version, platform and file name), with the same country.

## What the download site records

skullburglar.stz.sh is hosted by Cloudflare. For each of these it keeps a count, not a log of people:

- **Page views and visits:** the page, the site that sent you (the referrer) and your country. This uses Cloudflare Web Analytics, which sets no cookies.
- **Downloads:** the version, platform and file name of each package download, your country, and whether it came from the page or the launcher.
- **Update checks:** the three values above, your country, and whether it came from the launcher or from the download page reading the release list.

## What we never collect

- **No identifier:** no install ID, device ID, account or advertising ID.
- **No gameplay data:** no saves, no play time, no progress, no screenshots.
- **No crash reports:** nothing is sent when the game crashes. Logs stay on your computer unless you save a diagnostics file in the launcher and send it to us yourself. That file hides your user name, computer name and home folder.
- **No address stored by us:** our counts hold no internet addresses.

## Where it goes and how long we keep it

- **Cloudflare:** Analytics Engine (the counts above) keeps data for about three months, and Web Analytics (page views) for as long as Cloudflare does.
- **Our daily export:** each day we copy the counts to a private file, grouped by day, country, version, platform, renderer and file. It holds no addresses and nothing that identifies a person. We keep these files so we can see how use changes over time.
- **Who sees it:** only the project's developers. We don't sell it or share it.

## How to turn it off

- **Launcher:** open Updates and switch off "Check for new versions". The launcher then makes no request at all, and you check for new versions yourself on the download page.
- **Command line:** start with `--check_updates=false`.
- **RecompLauncher:** when RecompLauncher starts the game, it installs the updates, so the check never runs.
- **Website:** use a content blocker or turn off scripts to stop the page view counting.

## Questions

[Open an issue](https://github.com/nlwstein/skullburglar/issues) if anything here doesn't match what you see. This page and the launcher's check are tested against each other, so the list of fields above is always the real one.
