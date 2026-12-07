#!/bin/sh
# Writes share/mistserver/SHA256SUMS into a package's install root: one line per installed file,
# "<sha256 in lowercase hex><two spaces><path relative to the root>", sorted by path in byte
# order. Symbolic links are listed with the hash of what they point to, so
# `cd <root> && sha256sum -c share/mistserver/SHA256SUMS` checks an installed package. The list
# leaves out itself. Run it after the last change to the files (after signing, on macOS).
#
# Usage: scripts/package-manifest.sh <install-root>
set -eu

if [ "$#" -ne 1 ] || [ ! -d "$1" ]; then
  echo "usage: $0 <install-root>" >&2
  exit 2
fi
root=$1
manifest=share/mistserver/SHA256SUMS

if command -v sha256sum >/dev/null 2>&1; then
  hash() { sha256sum -- "$1" | cut -d ' ' -f 1; }
elif command -v shasum >/dev/null 2>&1; then
  hash() { shasum -a 256 -- "$1" | cut -d ' ' -f 1; }
else
  echo "neither sha256sum nor shasum is available" >&2
  exit 1
fi

cd "$root"
mkdir -p share/mistserver
rm -f "$manifest"
list=$(mktemp)
out=$(mktemp)
trap 'rm -f "$list" "$out"' EXIT
# Paths with a newline cannot be listed one per line; a package never has them.
find . \( -type f -o -type l \) ! -path "./$manifest" -print | sed 's|^\./||' | LC_ALL=C sort >"$list"
if grep -q '[[:cntrl:]]' "$list"; then
  echo "a packaged path holds a control character" >&2
  exit 1
fi
while IFS= read -r path; do
  # A link that points at nothing has no content to list: the package is broken.
  sum=$(hash "$path") && [ -n "$sum" ] || { echo "cannot hash $path" >&2; exit 1; }
  printf '%s  %s\n' "$sum" "$path"
done <"$list" >"$out"
cp "$out" "$manifest"
chmod 0644 "$manifest"
echo "wrote $root/$manifest: $(wc -l <"$manifest" | tr -d ' ') files"
