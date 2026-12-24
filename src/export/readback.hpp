#pragma once
// In-memory entry points of the read-back parser (export_read.cpp). read_export() reads the files and calls these;
// the fuzz targets (tests/fuzz/) call them directly on arbitrary bytes.
#include <string>

#include "bytes.hpp"
#include "deckhand/export/export.hpp"

namespace deckhand::usbexport::detail {

// export.pdb: tables, playlists and tracks with their names resolved. The tracks' analysis files are not read.
bool parse_export_pdb(const Bytes& db, ReadExport& out, std::string& error);

// One ANLZ file into `rt` (kind 0 = .DAT, 1 = .EXT, 2 = .2EX). `error` names no file.
bool parse_anlz(const Bytes& data, ReadTrack& rt, int kind, std::string& error);

// exportExt.pdb: tags and track-tag links. Returns false (and leaves `out` unchanged) when the header is unusable.
bool parse_ext_db(Bytes db, ReadExport& out);

}  // namespace deckhand::usbexport::detail
