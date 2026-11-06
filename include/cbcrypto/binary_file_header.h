/*
 *     Copyright 2026-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */
#pragma once

#include <cbcrypto/common.h>
#include <cbcrypto/encrypted_file_header.h>
#include <cstdint>
#include <string>
#include <string_view>

namespace cb::crypto {

/** The encryption used in a Couchbase Binary File */
enum class Encryption : uint8_t {
    None = 0,
    AES_256_GCM = 1,
};
std::string format_as(Encryption encryption);

/**
 * The checksum used for each chunk in an unencrypted Couchbase Binary File.
 * A checksum is mandatory, so 0 is not a valid value.
 */
enum class Checksum : uint8_t {
    /** CRC-32C (Castagnoli) */
    CRC32C = 1,
    /** CRC-32 (IEEE 802.3, as used by zlib and Erlang's erlang:crc32/1) */
    CRC32 = 2,
};
std::string format_as(Checksum checksum);

/**
 * Calculate the checksum of the provided data
 *
 * @param checksum The checksum algorithm to use
 * @param data The data to calculate the checksum of
 * @return The calculated checksum
 */
[[nodiscard]] uint32_t calculate_checksum(Checksum checksum,
                                          std::string_view data);

/**
 * The variable size header of a Couchbase Binary File. See
 * BinaryFileFormat.md for a description of the format.
 */
class BinaryFileHeader {
public:
    constexpr static std::string_view Magic = {"\0Couchbase Binary File\0", 23};
    /**
     * The number of bytes needed to determine the header length (magic,
     * version and header length)
     */
    constexpr static std::size_t PrefixSize = Magic.size() + 1 + 2;
    /** The number of PBKDF2 iterations is the encoded value times this */
    constexpr static unsigned int PbkdfIterationMultiplier = 1024;
    /** The minimum salt length when key derivation is used */
    constexpr static std::size_t MinimumSaltLength = 16;
    /** The salt length used for new files */
    constexpr static std::size_t DefaultSaltLength = 16;

    /**
     * Create a header for an unencrypted file
     *
     * @param compression The compression used for the chunks
     * @param checksum The checksum used for the chunks
     */
    BinaryFileHeader(Compression compression, Checksum checksum);

    /**
     * Create a header for a file encrypted with the provided key. A random
     * salt is generated when key derivation is used.
     *
     * @param compression The compression used for the chunks
     * @param kdk The key to encrypt the file with
     * @throws std::invalid_argument if the key can't be used
     */
    BinaryFileHeader(Compression compression, const KeyDerivationKey& kdk);

    /** Does the provided data start with the magic */
    [[nodiscard]] static bool has_magic(std::string_view data);

    /**
     * Get the header length from the start of a file
     *
     * @param data The first (at least PrefixSize) bytes of the file
     * @return The total size of the header
     * @throws std::runtime_error if the data isn't a supported header
     */
    [[nodiscard]] static std::size_t get_header_length(std::string_view data);

    /**
     * Parse and validate a header
     *
     * @param data The complete header (header length bytes)
     * @return The parsed header
     * @throws std::runtime_error if the header is invalid or not supported
     */
    [[nodiscard]] static BinaryFileHeader parse(std::string_view data);

    [[nodiscard]] Compression get_compression() const {
        return compression;
    }
    [[nodiscard]] Encryption get_encryption() const {
        return encryption;
    }
    [[nodiscard]] bool is_encrypted() const {
        return encryption != Encryption::None;
    }
    /** Get the checksum type (only used for unencrypted files) */
    [[nodiscard]] Checksum get_checksum() const {
        return checksum;
    }
    /** Get the key derivation method (only used for encrypted files) */
    [[nodiscard]] KeyDerivationMethod get_key_derivation() const {
        return key_derivation;
    }
    /** Get the number of iterations for PBKDF2 */
    [[nodiscard]] unsigned int get_pbkdf_iterations() const;
    /**
     * Set the number of iterations for PBKDF2
     *
     * @param target The desired number of iterations
     * @return The actual number set (rounded up to a multiple of 1024 and
     *         capped at 255 * 1024)
     */
    unsigned int set_pbkdf_iterations(unsigned int target);
    /** Get the key identifier (only used for encrypted files) */
    [[nodiscard]] std::string_view get_id() const {
        return id;
    }
    /** Get the raw salt bytes (only used for encrypted files) */
    [[nodiscard]] std::string_view get_salt() const {
        return salt;
    }

    /** Encode the header to the on disk representation */
    [[nodiscard]] std::string encode() const;

    /**
     * Derive the encryption key for the file
     *
     * @param kdk The key derivation key identified by the header
     * @return The key to use for encryption
     */
    [[nodiscard]] std::string derive_key(const KeyDerivationKey& kdk) const;

protected:
    BinaryFileHeader() = default;

    Compression compression = Compression::None;
    Encryption encryption = Encryption::None;
    Checksum checksum = Checksum::CRC32C;
    KeyDerivationMethod key_derivation = KeyDerivationMethod::NoDerivation;
    uint8_t pbkdf_iterations = 0;
    std::string id;
    std::string salt;
};

} // namespace cb::crypto
