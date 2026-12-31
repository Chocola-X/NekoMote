#!/bin/bash
# Called only after all baseline jobs pass. No build or asset discovery here.
set -euo pipefail
TAG="${1:?version tag required}"
PACKAGES_DIR="${2:?package directory required}"
if [[ ! "$TAG" =~ ^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$ ]]; then
    echo 'Expected a stable version tag such as v0.5.0' >&2
    exit 1
fi

TOOLS_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
cd "$PACKAGES_DIR"
PACKAGES=(nekomote-native-almalinux8-x86_64 nekomote-native-almalinux8-aarch64
    nekomote-plasma5-ubuntu20-x86_64 nekomote-plasma5-ubuntu20-aarch64
    nekomote-plasma6-debian12-x86_64 nekomote-plasma6-debian12-aarch64
    nekomote-layer-shell-debian12-x86_64 nekomote-layer-shell-debian12-aarch64
    nekomote-x11-almalinux8-x86_64 nekomote-x11-almalinux8-aarch64
    nekomote-gnome45-ubuntu22-x86_64 nekomote-gnome45-ubuntu22-aarch64)
ARCHIVES=()
for package in "${PACKAGES[@]}"; do ARCHIVES+=("$package.tar.gz"); done
FILES=(*)
if (( ${#FILES[@]} != ${#PACKAGES[@]} * 2 )); then
    echo 'Expected exactly one archive and one SHA256 file per release package' >&2
    exit 1
fi
ASSETS=()
for archive in "${ARCHIVES[@]}"; do
    checksum="$archive.sha256"
    test -f "$archive" && test -s "$archive"
    test -f "$checksum" && test -s "$checksum"
    # Bind each checksum to its expected basename before sha256sum reads it.
    read -r digest recorded_name extra < "$checksum"
    if [[ ! "$digest" =~ ^[0-9a-f]{64}$ || "$recorded_name" != "$archive" || -n "$extra" ]]; then
        echo "Invalid checksum record: $checksum" >&2
        exit 1
    fi
    sha256sum --check --strict "$checksum"
    if [[ "$archive" == nekomote-plasma*.tar.gz ]]; then
        python3 "$TOOLS_DIR/plasma_distribution.py" verify-bundle "$archive" \
            --package-version "${TAG#v}"
    fi
    ASSETS+=("$archive" "$checksum")
done

: "${GH_REPO:?GitHub repository required}"
: "${GH_TOKEN:?GitHub token required}"
# Retry an interrupted draft upload, but never replace a published version.
if draft="$(gh release view "$TAG" --json isDraft --jq '.isDraft')"; then
    if [[ "$draft" != true ]]; then
        echo "Release $TAG is already published; use a new version tag" >&2
        exit 1
    fi
else
    notes_file="$TOOLS_DIR/../docs/releases/$TAG.md"
    notes_args=()
    if [[ -f "$notes_file" ]]; then
        notes_args=(--notes-file "$notes_file")
    fi
    gh release create "$TAG" --verify-tag --draft --title "NekoMote $TAG" \
        --generate-notes "${notes_args[@]}"
fi
gh release upload "$TAG" "${ASSETS[@]}" --clobber
# An upload failure leaves a draft, never a publicly incomplete release.
gh release edit "$TAG" --draft=false --prerelease=false --latest
