#!/bin/sh
# Writes the README.txt that ships inside openyamm-switch.zip.
#
# This lives in a file rather than inside the workflow's run: block for one reason: the CI image has no bash,
# every step runs under sh (dash), and a bash-only construct there fails at execution time - after a 20 minute
# build, in the last step, taking the artifact with it. A script can be checked with `sh -n` and run locally
# before it is trusted, so the packaging step now only moves files and calls this.
#
# usage: switch-readme.sh <output-file> <ci-run-number>
set -eu

out=$1
run_number=$2

# switch-version.txt is the identity a console compares before it updates; read it, do not restate it here.
upstream_version=$(sed -n 's/^[[:space:]]*upstream[[:space:]]*=[[:space:]]*//p' switch-version.txt | tr -d '[:space:]')
port_revision=$(sed -n 's/^[[:space:]]*revision[[:space:]]*=[[:space:]]*//p' switch-version.txt | tr -d '[:space:]')

# No ${VAR:0:8}: that is bash. cut is what dash has.
short_sha=$(printf '%s' "${GITHUB_SHA:-unknown}" | cut -c1-8)

cat > "$out" <<EOR
OpenYAMM for Nintendo Switch
============================
Build: v${upstream_version}-r${port_revision}  run=${run_number}  sha=${short_sha}  ref=${GITHUB_REF_NAME:-unknown}
Built: $(date -u +%Y-%m-%dT%H:%M:%SZ)

Copy this whole folder to the SD card as  SD:/switch/openyamm/

  SD:/switch/openyamm/OpenYAMM.nro
  SD:/switch/openyamm/runtime/shaders/essl/*.bin   (146 files)
  SD:/switch/openyamm/assets/                      (game content, downloaded)

Start it with title takeover (hold R while opening an installed game from the
HOME menu), not in applet mode: applet mode only has about 100 MB of memory.

The first start downloads the game content (211 packs, about 5.9 GB) and shows
a progress window. Downloads resume: start the game again and it continues
with the .part files.

The sixth page (Web of Worlds) is optional: create an empty file
SD:/switch/openyamm/preview_worlds.on, or set include_preview_worlds=1 under
[gameplay] in settings.ini, then Settings > Updates > Check Now. That is 61
more packs (about 0.8 GB, 6.65 GB in total).

Once the game has run once, set [logging] enabled=false in settings.ini to stop
the per-frame log writes. With it on, a failed start writes the reason to:

  SD:/switch/openyamm/bootstrap.log     (content download)
  SD:/switch/openyamm/openyamm.log      (game)

That log's second line names this build: "[build] v<upstream>-r<revision>
run=<ci run> ... sha=<commit>". Quote it when reporting a problem.
EOR
