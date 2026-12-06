#!/bin/sh
# Hand-written light sources: docs/diagrams/*.svg.
# Produces docs/img/<name>.svg (copy) and docs/img/<name>-dark.svg (colour tokens swapped).
# Optional: render.sh <png-dir> rasterises every SVG for a visual check (needs python3 with cairosvg).
set -e
cd "$(dirname "$0")"
mkdir -p ../img
for f in *.svg; do
  n="${f%.svg}"
  cp "$f" "../img/$n.svg"
  sed -e 's/#fffffd/#0d1117/g' -e 's/#ffffff/#161b22/g' -e 's/#fefefe/#1c2128/g' -e 's/#d0d7de/#30363d/g' -e 's/#c9d1d9/#3d444d/g' \
      -e 's/#1f2933/#e6edf3/g' -e 's/#52606d/#9da7b3/g' \
      -e 's/#e6f3ff/#0c2d4a/g' -e 's/#0099ff/#3aa9ff/g' -e 's/#0070c0/#58b4ff/g' \
      -e 's/#e8f5ec/#0f2d1c/g' -e 's/#2f8f5b/#3fb27a/g' -e 's/#1f6b42/#56d28f/g' \
      -e 's/#eceefe/#1d2150/g' -e 's/#5b5fc7/#8b8ff0/g' -e 's/#4347a8/#a5a8ff/g' \
      -e 's/#fdf3df/#3a2a08/g' -e 's/#c58a12/#e0a526/g' -e 's/#8a5d00/#f0b93a/g' \
      -e 's/#fdeaea/#3d1618/g' -e 's/#c0392b/#f2706a/g' -e 's/#a12a20/#ff8d87/g' \
      -e 's/#f3f5f8/#21262d/g' -e 's/#9aa4b2/#6e7681/g' \
      "$f" > "../img/$n-dark.svg"
done
if [ -n "$1" ]; then
  mkdir -p "$1"
  for f in ../img/*.svg; do
    python3 -c "import cairosvg,sys; cairosvg.svg2png(url=sys.argv[1], write_to=sys.argv[2], output_width=1600)" "$f" "$1/$(basename "${f%.svg}").png"
  done
fi
