`read` selectors (and `write` targets) for sources other than text files, directories and URLs.

- SQLite: file.db tables; :table schema/rows; :table:key by primary key; ?limit=, ?where=, ?q=SELECT.
- Archives: ZIP/JAR/APK/WHL, TAR, TAR.GZ/TGZ, GZ; member via archive.ext:member/path.
- Video requires ffmpeg/ffprobe: bare preview grid+metadata, :412 frame, :1h5m42s/:90s/:01:23 time.
- SVG/SVGZ default text; :img rasterizes an SVG/SVGZ into an image, :raw original.
  - Raster images (PNG, JPEG) need no selector; :img rejects them.
- Merge conflicts: :conflicts lists one line per unresolved merge block.
- `write` targets:
  - archive.ext:member: ZIP and tar families, writable.
  - db.sqlite:table: insert.
  - db.sqlite:table:key: JSON update, empty content deletes.
