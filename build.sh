#!/usr/bin/env bash
# Builds the Rex Sessions sidebar plugin against the Konsole that is installed, and installs it
# for this user. Run it again after every Konsole upgrade: Konsole ignores a plugin built for
# another release (it compares YY.MM), so a stale build is skipped, never crashes Konsole.
#
#   ./build.sh            build and install
#   ./build.sh --check    only say whether the installed plugin matches the installed Konsole
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
work="$here/work"
dest="$HOME/.local/lib/qt6/plugins/konsoleplugins"
envfile="$HOME/.config/plasma-workspace/env/konsole-rex-sidebar.sh"
stamp="$dest/konsole_rexsidebarplugin.version"

full=$(pacman -Q konsole | awk '{print $2}')   # e.g. 26.08.3-1
ver=${full%-*}

if [[ ${1:-} == --check ]]; then
    built=$(cat "$stamp" 2>/dev/null || echo none)
    if [[ $built == "$full" ]]; then echo "up to date ($full)"; else echo "stale: built for $built, Konsole is $full. Run $0"; exit 1; fi
    exit 0
fi

mkdir -p "$work"

# Download a KDE tarball once and check it against the sha256 in Arch's PKGBUILD for that release.
fetch() { # url archpkg archtag file
    local url=$1 pkg=$2 tag=$3 file="$work/$4"
    if [[ ! -f $file ]]; then
        echo "==> downloading $4"
        curl -fL --progress-bar -o "$file.part" "$url" && mv "$file.part" "$file"
    fi
    local want
    want=$(curl -fsL "https://gitlab.archlinux.org/archlinux/packaging/packages/$pkg/-/raw/$tag/PKGBUILD" \
        | sed -n "/^sha256sums=/{s/^sha256sums=('\([0-9a-f]*\)'.*/\1/p;q}")
    [[ -n $want ]] || { echo "could not read Arch's checksum for $pkg $tag" >&2; exit 1; }
    echo "$want  $file" | sha256sum -c --quiet - || { echo "checksum mismatch for $file" >&2; rm -f "$file"; exit 1; }
}

# Konsole source, same release as the installed package.
fetch "https://download.kde.org/stable/release-service/$ver/src/konsole-$ver.tar.xz" konsole "$full" "konsole-$ver.tar.xz"
src="$work/konsole-$ver"
if [[ ! -d $src ]]; then
    tar -C "$work" -xf "$work/konsole-$ver.tar.xz"
fi
ln -sfn "$here/plugin" "$src/src/plugins/RexSidebar"
grep -q RexSidebar "$src/src/plugins/CMakeLists.txt" || echo 'add_subdirectory(RexSidebar)' >> "$src/src/plugins/CMakeLists.txt"

# extra-cmake-modules is only needed to build. Use the system one if present, else a private copy
# matching the installed KDE Frameworks (it is CMake files only, nothing is compiled).
ecm_args=()
if ! pacman -Q extra-cmake-modules &>/dev/null; then
    kf_full=$(pacman -Q kcoreaddons | awk '{print $2}')   # e.g. 6.32.0-1
    kf=${kf_full%-*}
    ecm_prefix="$work/ecm-$kf"
    if [[ ! -d $ecm_prefix ]]; then
        fetch "https://download.kde.org/stable/frameworks/${kf%.*}/extra-cmake-modules-$kf.tar.xz" extra-cmake-modules "$kf_full" "ecm-$kf.tar.xz"
        rm -rf "$work/ecm-src"; mkdir -p "$work/ecm-src"
        tar -C "$work/ecm-src" --strip-components=1 -xf "$work/ecm-$kf.tar.xz"
        cmake -S "$work/ecm-src" -B "$work/ecm-src/build" -G Ninja -DBUILD_TESTING=OFF -DBUILD_DOC=OFF \
            -DCMAKE_INSTALL_PREFIX="$ecm_prefix" >/dev/null
        cmake --install "$work/ecm-src/build" >/dev/null
    fi
    ecm_args=(-DECM_DIR="$ecm_prefix/share/ECM/cmake")
fi

# Same options as Arch's build (cmake -DBUILD_TESTING=OFF), so the headers match the installed libraries.
build="$work/build-$ver"
cmake -S "$src" -B "$build" -G Ninja -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_SKIP_BUILD_RPATH=ON "${ecm_args[@]}" >/dev/null
echo "==> building (the first build also compiles Konsole's libraries, a few minutes)"
cmake --build "$build" --target konsole_rexsidebarplugin

so=$(find "$build" -name konsole_rexsidebarplugin.so -print -quit)
mkdir -p "$dest"
install -m 0755 "$so" "$dest/konsole_rexsidebarplugin.so"
echo "$full" > "$stamp"

# Let Konsole find plugins under ~/.local. Plasma sources this at every login. (environment.d would
# not work here: with lingering on, the systemd user manager only reads it at boot.)
if [[ ! -f $envfile ]]; then
    mkdir -p "$(dirname "$envfile")"
    cat > "$envfile" <<'ENV'
# Lets Konsole load the Rex Sessions plugin from ~/.local (see ~/konsole-rex-sidebar).
export QT_PLUGIN_PATH="$HOME/.local/lib/qt6/plugins${QT_PLUGIN_PATH:+:$QT_PLUGIN_PATH}"
ENV
    echo "==> wrote $envfile (takes effect at next login)"
fi

echo "==> installed $dest/konsole_rexsidebarplugin.so for Konsole $full"
echo "    try it now:  QT_PLUGIN_PATH=$HOME/.local/lib/qt6/plugins konsole"
