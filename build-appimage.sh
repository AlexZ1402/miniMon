#!/bin/sh
# Builds MiniMon-x86_64.AppImage. Needs: gcc, pkg-config, libXft headers, appimagetool
# (in PATH or at ./tools/appimagetool).
set -e
cd "$(dirname "$0")"
make -B
APPDIR=build/AppDir
rm -rf "$APPDIR"
mkdir -p "$APPDIR/usr/bin" "$APPDIR/usr/share/applications" "$APPDIR/usr/share/icons/hicolor/scalable/apps"
cp build/minimon "$APPDIR/usr/bin/"
cp packaging/minimon.desktop "$APPDIR/usr/share/applications/"
cp packaging/minimon.svg "$APPDIR/usr/share/icons/hicolor/scalable/apps/"
cp packaging/minimon.desktop packaging/minimon.svg "$APPDIR/"
cp packaging/minimon.png "$APPDIR/.DirIcon"
cat > "$APPDIR/AppRun" <<'RUN'
#!/bin/sh
HERE="$(dirname "$(readlink -f "$0")")"
exec "$HERE/usr/bin/minimon" "$@"
RUN
chmod +x "$APPDIR/AppRun"
TOOL=$(command -v appimagetool || echo ./tools/appimagetool)
VERSION=$(sed -n 's/^#define MINIMON_VERSION "\(.*\)"/\1/p' src/minimon.c)
OUT="MiniMon-$VERSION-x86_64.AppImage"
ARCH=x86_64 VERSION="$VERSION" "$TOOL" --no-appstream "$APPDIR" "$OUT"
ls -la "$OUT"
