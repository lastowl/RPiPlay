#!/usr/bin/env python3
"""Write the Homebrew Channel repository for a release.

usage: hbc-repo.py <ipk> <out-dir>

Writes apps.json (the index the Homebrew Channel reads), manifest.json, the
icons and description.html (from hbc-description.html) into out-dir, for the gh-pages branch that serves
https://lastowl.github.io/RPiPlay/apps.json. The ipk must be the exact file
attached to the GitHub release v<version>: its size and SHA-256 go in the
manifest, and the TV refuses a download that does not match.
"""
import hashlib
import json
import os
import shutil
import sys

REPO = "https://github.com/lastowl/RPiPlay"
SITE = "https://lastowl.github.io/RPiPlay"
HERE = os.path.dirname(os.path.abspath(__file__))


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    ipk, out = sys.argv[1], sys.argv[2]
    info = json.load(open(os.path.join(HERE, "app", "appinfo.json")))
    name = os.path.basename(ipk)
    want = "%s_%s_all.ipk" % (info["id"], info["version"])
    if name != want:
        sys.exit("expected %s for appinfo version %s, got %s" % (want, info["version"], name))
    data = open(ipk, "rb").read()

    manifest = {
        "id": info["id"],
        "version": info["version"],
        "type": info["type"],
        "title": info["title"],
        "appDescription": "AirPlay screen mirroring from an iPhone or iPad, with sound.",
        "iconUri": SITE + "/largeIcon.png",
        "sourceUrl": REPO,
        "rootRequired": "optional",
        "ipkUrl": "%s/releases/download/v%s/%s" % (REPO, info["version"], name),
        "ipkHash": {"sha256": hashlib.sha256(data).hexdigest()},
        "ipkSize": len(data),
    }
    index = {
        "paging": {"page": 1, "count": 1, "maxPage": 1, "itemsTotal": 1,
                   "prevUrl": None, "nextUrl": None},
        "packages": [{
            "id": info["id"],
            "title": info["title"],
            "iconUri": manifest["iconUri"],
            "manifestUrl": SITE + "/manifest.json",
            "manifest": manifest,
            "pool": "main",
            "category": "multimedia",
            "shortDescription": "AirPlay mirroring from iPhone and iPad (tested on webOS 2.2)",
            "fullDescriptionUrl": SITE + "/description.html",
        }],
    }
    os.makedirs(out, exist_ok=True)
    for fname, obj in (("apps.json", index), ("manifest.json", manifest)):
        with open(os.path.join(out, fname), "w") as f:
            json.dump(obj, f, indent=1)
            f.write("\n")
    for icon in ("icon.png", "largeIcon.png"):
        shutil.copy(os.path.join(HERE, "app", icon), os.path.join(out, icon))
    shutil.copy(os.path.join(HERE, "hbc-description.html"), os.path.join(out, "description.html"))
    print("wrote %s/apps.json for %s %s" % (out, info["id"], info["version"]))


main()
