# MiniMon

**Winziger Echtzeit-Systemmonitor für Linux, im Stil von htop, als einzelnes AppImage.**
*Tiny real-time system monitor for Linux (htop-style), shipped as a single AppImage.*

![MiniMon](screenshot.png)

MiniMon zeigt in einem kleinen, rahmenlosen Fenster (Start mit 320×240, frei skalierbar), was dein System gerade tut. Auf Wunsch bleibt es immer im Vordergrund.
Es liest `/proc` direkt aus und zeichnet mit Xlib und Xft. Es braucht kein Toolkit und keine Laufzeitumgebung, das Programm selbst ist etwa 35 KB groß und braucht unter 1 % CPU.

Version: **0.7b** · Lizenz: **MIT** (komplett Open Source)

## Download
Unter [**Releases**](../../releases/latest) findest du:
- `MiniMon-0.7b-x86_64.AppImage`: zum direkten Starten
- `miniMon-0.7b-source.tar.gz`: der Quellcode
- `MiniMon-0.7b-win-x64_test.exe`: Windows-Testversion (siehe unten)

```sh
chmod +x MiniMon-0.7b-x86_64.AppImage
./MiniMon-0.7b-x86_64.AppImage        # oder mit -t: immer im Vordergrund
```
Fehlt auf dem System FUSE, startest du es mit `--appimage-extract-and-run`.

### Windows (x64) – Testversion
`MiniMon-0.7b-win-x64_test.exe` ist eine einzelne EXE ohne Installation (ca. 340 KB) für Windows 10 und 11.
Sie ist eine eigene Umsetzung mit der Windows-API ([src/minimon_win.c](src/minimon_win.c)) und hat dieselbe Oberfläche und Bedienung wie die Linux-Version.
- Statt „Load“ zeigt sie Uptime, Prozesse und Threads, denn Windows kennt keinen Load Average. Statt Swap zeigt sie die Auslagerungsdatei.
- Geschützte Systemprozesse zeigen ohne Administratorrechte 0 % CPU und 0 % RAM.
- Einstellungen liegen in `%APPDATA%\minimon.conf`, die Optionen öffnest du mit `-h`.
- **Noch nicht auf echtem Windows getestet** (nur unter Wine), daher der Zusatz `_test`.

## Anzeige
- CPU gesamt, ein Mini-Balken pro Kern, RAM und Swap
- Load, Uptime, Anzahl der Prozesse
- Prozessliste mit PID, CPU %, MEM % und Name, aktualisiert jede Sekunde

## Fenster
- Startet **ohne Rahmen**. Ein 1 px breiter Umriss zeigt die Fensterkante an.
- **Verschieben:** irgendwo ins Fenster klicken und ziehen. **Größe ändern:** an einem Rand oder einer Ecke ziehen.
- **Immer im Vordergrund:** Taste `a` oder Option `-t`. Ist es aktiv, zeigt ein kleines gelbes Quadrat oben links das an.
- Fensterrahmen bei Bedarf mit Taste `b` oder Option `-b` einschalten.
- Einstellungen (Vordergrund, Rahmen, Schriftgröße, Sortierung, Position und Größe) werden in `~/.config/minimon.conf` gespeichert.

## Tasten
| Taste | Funktion |
|---|---|
| `c` `m` `p` `n` oder Klick auf eine Spaltenüberschrift | Sortieren nach CPU / MEM / PID / Name |
| `k` | Kernel-Threads ein- und ausblenden |
| `+` `-` oder Strg+Mausrad | Schriftgröße |
| `a` | Immer im Vordergrund ein und aus |
| `b` | Fensterrahmen ein und aus |
| `h`, `?`, Rechtsklick | Hilfe ein- und ausblenden |
| Mausrad, ↑ ↓, Bild ↑ ↓, Pos1, Ende | Scrollen |
| `q`, `Esc` | Beenden |

Optionen (überschreiben die gespeicherten Einstellungen):
`-t` / `-T` Vordergrund an/aus · `-b` / `-B` Rahmen an/aus · `-f 9` Schriftgröße in Punkt · `-v` Version

![Hilfe](screenshot-hilfe.png)

## Selbst bauen
Benötigt: `gcc`, `make`, `pkg-config` sowie die Entwicklerpakete von libX11 und libXft
(Arch: `libxft`, Debian/Ubuntu: `libxft-dev libx11-dev`, Fedora: `libXft-devel`).

```sh
make                  # Binary: build/minimon
./build-appimage.sh   # AppImage; appimagetool muss im PATH oder unter ./tools/appimagetool liegen
make windows          # Windows-EXE (Cross-Compiler mingw-w64 nötig, Arch: mingw-w64-gcc)
```

## Kompatibilität
- x86_64, X11 oder Wayland über XWayland (KDE, GNOME, Sway und andere)
- glibc 2.34 oder neuer (Ubuntu 22.04+, Debian 12+, Fedora 35+, Arch und Ableger)
- libX11 und libXft, auf praktisch jedem Linux-Desktop vorhanden

## Lizenz
MIT, siehe [LICENSE](LICENSE).
