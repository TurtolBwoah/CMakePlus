#!/bin/sh
# Installs Windhover into ~/.windhover (or $WINDHOVER_HOME). Run it again to update.
#   curl -fsSL https://raw.githubusercontent.com/TurtolBwoah/Windhover/main/install.sh | sh
set -eu

fail() { echo "windhover install: $*" >&2; exit 1; }

# Everything is inside main, so a half-downloaded script does nothing.
main() {
    api=${WINDHOVER_API:-https://api.github.com/repos/TurtolBwoah/Windhover/releases?per_page=100}
    dir=${WINDHOVER_HOME:-$HOME/.windhover}

    case $(uname -s) in
        Linux) os=linux ;;
        Darwin) os=macos ;;
        *) fail "there is no download for $(uname -s). On Windows, use install.ps1." ;;
    esac
    case $(uname -m) in
        x86_64 | amd64) arch=x64 ;;
        arm64 | aarch64) arch=arm64 ;;
        *) fail "there is no download for $(uname -m) processors" ;;
    esac
    for tool in curl unzip; do
        command -v $tool >/dev/null 2>&1 || fail "$tool is needed, please install it first"
    done

    # Newest first. The repository also has releases that are not Windhover itself,
    # so "latest" is not enough: take the first one with a download for this system.
    releases=$(curl -fsSL "$api") || fail "cannot reach $api"
    url=$(printf '%s' "$releases" |
        grep -o "\"browser_download_url\": *\"[^\"]*/windhover-[0-9.]*-$os-$arch\.zip\"" |
        head -n 1 | cut -d '"' -f 4)
    [ -n "$url" ] || fail "no release has a download for $os $arch yet"

    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    zip=${url##*/}
    echo "Downloading $zip"
    curl -fsSL -o "$tmp/$zip" "$url"
    curl -fsSL -o "$tmp/$zip.sha256" "$url.sha256"
    (
        cd "$tmp"
        if command -v sha256sum >/dev/null 2>&1; then sha256sum -c "$zip.sha256"; else shasum -a 256 -c "$zip.sha256"; fi
    ) >/dev/null || fail "the download does not match its checksum"
    unzip -q "$tmp/$zip" -d "$tmp"

    # Copy over, never delete the folder: WINDHOVER_HOME may hold other things.
    mkdir -p "$dir/bin"
    rm -f "$dir/bin/wind" "$dir/bin/ninja"
    cp -R "$tmp/${zip%.zip}/." "$dir/"
    version=$("$dir/bin/wind" --version) || fail "wind was installed in $dir/bin but does not run on this system (Linux needs glibc 2.36 or newer)"
    echo "Installed $version in $dir/bin"
    add_to_path "$dir/bin"
}

add_to_path() {
    case ":$PATH:" in *":$1:"*) return ;; esac
    line="export PATH=\"\$PATH:$1\""
    case ${SHELL:-} in
        */zsh) rc=${ZDOTDIR:-$HOME}/.zshrc ;;
        */bash) if [ "$(uname -s)" = Darwin ]; then rc=$HOME/.bash_profile; else rc=$HOME/.bashrc; fi ;;
        */fish)
            rc=$HOME/.config/fish/config.fish
            line="set -gx PATH \$PATH \"$1\""
            mkdir -p "${rc%/*}" ;;
        *) rc=$HOME/.profile ;;
    esac
    grep -qxF "$line" "$rc" 2>/dev/null || printf '\n%s\n' "$line" >>"$rc"
    echo "Added $1 to your PATH in $rc. Open a new terminal, then run: wind doctor"
}

main
