/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * See the LICENSE file in the root of the repository for more information.
 */

#ifndef GENOGROVE_IO_GG_FORMAT_HPP
#define GENOGROVE_IO_GG_FORMAT_HPP

#include <array>
#include <cstdint>
#include <iosfwd>

namespace genogrove::io {

    /// Payload type tag stored in the .gg header so a reader can dispatch
    /// to the correct grove instantiation.
    enum class gg_payload_type : uint8_t {
        // 0x01 was the BED index with a bed_entry for each record. 0x02 was the
        // flat GFF index (one key per line) and 0x03 the linked model with the
        // attributes as a list of pairs; they have the same stream types as
        // 0x04, so only this tag tells them apart. gg_header::read() rejects
        // all three.
        GFF = 0x04,  ///< linked GFF/GTF model, attributes as one block (gff_attributes)
        /// The number of the chromosome name, and columns 4 and up as one text;
        /// the names are in a registry before the grove. This is the payload
        /// type of the CLI (handlers::bed::bed_record), not gio::bed_entry.
        BED = 0x05,
    };

    /// On-disk header for a serialised grove (.gg file).
    ///
    /// The header is 12 bytes of plain (uncompressed) data preceding the
    /// block-structured grove payload, so a .gg file can be identified and
    /// validated without decompressing first. A BED index of the CLI has its
    /// chromosome names between the two.
    ///
    /// Layout:
    ///   offset  size  field
    ///        0     4  magic           = "GROV"
    ///        4     1  format_major    = 0   (pre-1.0; format still evolving, may break)
    ///        5     1  format_minor    = 4   (block-structured payload; see grove serialize)
    ///        6     1  lib_major       = genogrove_VERSION_MAJOR (informational)
    ///        7     1  lib_minor       = genogrove_VERSION_MINOR (informational)
    ///        8     1  lib_patch       = genogrove_VERSION_PATCH (informational)
    ///        9     1  payload_type    (GFF = 0x04, BED = 0x05; 0x01 to 0x03 are retired)
    ///       10     2  reserved        (zero)
    ///
    /// Format 0.4 adds a key/data/edge type tag after the grove stream magic, so a
    /// reader instantiated with different template arguments fails fast. Every
    /// integer, enum, float and double the library writes is fixed-width
    /// little-endian (positions as 8 bytes), so those values read the same on any
    /// platform. Payloads that use the raw-struct fallback are not portable.
    ///
    /// The payload is block-structured and random-access-capable:
    /// a plain directory (per-index root block ids + block metadata) followed by
    /// independently zlib-compressed, length-prefixed node and external-key
    /// blocks, each key's edges recorded as an outgoing then an incoming list so
    /// either endpoint's block surfaces that side of an edge on its own. Earlier
    /// formats (0.1 whole-file zlib stream; 0.2 block-structured but forward-only
    /// edges) are not readable by this build — no serialization back-compat is
    /// maintained; regenerate the index.
    ///
    /// While format_major == 0 the format is still evolving. read() requires an
    /// exact match on (format_major, format_minor) and throws std::runtime_error
    /// otherwise. The lib_* fields are informational only and never cause rejection.
    struct gg_header {
        static constexpr std::array<char, 4> MAGIC = {'G', 'R', 'O', 'V'};
        static constexpr uint8_t CURRENT_FORMAT_MAJOR = 0;
        static constexpr uint8_t CURRENT_FORMAT_MINOR = 4;
        static constexpr std::size_t SIZE = 12;

        uint8_t format_major = CURRENT_FORMAT_MAJOR;
        uint8_t format_minor = CURRENT_FORMAT_MINOR;
        uint8_t lib_major = 0;
        uint8_t lib_minor = 0;
        uint8_t lib_patch = 0;
        gg_payload_type payload_type = gg_payload_type::BED;

        /// Build a header stamped with the current library version and the
        /// given payload type. Use this at the writer side.
        [[nodiscard]] static gg_header current(gg_payload_type payload_type);

        /// Write the 12-byte header to a binary output stream.
        /// Throws std::runtime_error if the stream is in a bad state after writing.
        void write(std::ostream& os) const;

        /// Read and validate a 12-byte header from a binary input stream.
        ///
        /// Throws std::runtime_error on:
        ///   - short read (not enough bytes for a header)
        ///   - magic mismatch ("not a .gg file")
        ///   - unsupported (format_major, format_minor)
        ///   - unknown payload_type value
        ///
        /// A library-version difference (lib_major/minor/patch) does NOT cause
        /// rejection — those fields are informational and the read succeeds.
        [[nodiscard]] static gg_header read(std::istream& is);
    };

} // namespace genogrove::io

#endif // GENOGROVE_IO_GG_FORMAT_HPP
