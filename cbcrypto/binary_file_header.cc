/*
 *     Copyright 2026-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */
#include <cbcrypto/binary_file_header.h>

#include <cbcrypto/digest.h>
#include <cbcrypto/key_derivation.h>
#include <cbcrypto/symmetric.h>
#include <fmt/format.h>
#include <gsl/gsl-lite.hpp>
#include <platform/crc32c.h>
#include <zlib.h>
#include <algorithm>
#include <limits>

namespace cb::crypto {

/** Value for Label when deriving encryption key for Couchbase Binary File */
constexpr std::string_view CBF_KDF_LABEL = "Couchbase Binary File";
/** Prefix for Context (and PBKDF2 salt) for Couchbase Binary File */
constexpr std::string_view CBF_KDF_CONTEXT = "Couchbase Binary File/";
/** The only version currently supported */
constexpr uint8_t CBF_VERSION = 0;
/** The default number of PBKDF2 iterations for new files */
constexpr unsigned int CBF_DEFAULT_PBKDF_ITERATIONS = 128 * 1024;

std::string format_as(Encryption encryption) {
    switch (encryption) {
    case Encryption::None:
        return "None";
    case Encryption::AES_256_GCM:
        return "AES-256-GCM";
    }
    return fmt::format("Unknown-{}", static_cast<int>(encryption));
}

std::string format_as(Checksum checksum) {
    switch (checksum) {
    case Checksum::CRC32C:
        return "CRC32C";
    case Checksum::CRC32:
        return "CRC32";
    }
    return fmt::format("Unknown-{}", static_cast<int>(checksum));
}

uint32_t calculate_checksum(Checksum checksum, std::string_view data) {
    switch (checksum) {
    case Checksum::CRC32C:
        return crc32c(data);
    case Checksum::CRC32:
        return gsl::narrow_cast<uint32_t>(
                crc32_z(crc32_z(0, nullptr, 0),
                        reinterpret_cast<const Bytef*>(data.data()),
                        data.size()));
    }
    throw std::invalid_argument(
            fmt::format("calculate_checksum(): Unknown checksum {}", checksum));
}

BinaryFileHeader::BinaryFileHeader(Compression compression_, Checksum checksum_)
    : compression(compression_), checksum(checksum_) {
}

BinaryFileHeader::BinaryFileHeader(Compression compression_,
                                   const KeyDerivationKey& kdk)
    : compression(compression_),
      encryption(Encryption::AES_256_GCM),
      key_derivation(kdk.derivationMethod),
      id(kdk.id) {
    if (kdk.cipher != Cipher::AES_256_GCM) {
        throw std::invalid_argument(fmt::format(
                "BinaryFileHeader::BinaryFileHeader(): Unsupported cipher {}",
                kdk.cipher));
    }
    if (id.empty() || id.size() > std::numeric_limits<uint8_t>::max()) {
        throw std::invalid_argument(
                "BinaryFileHeader::BinaryFileHeader(): The key id must be "
                "1-255 bytes");
    }
    if (key_derivation != KeyDerivationMethod::NoDerivation) {
        salt.resize(DefaultSaltLength);
        randomBytes({salt.data(), salt.size()});
    }
    if (key_derivation == KeyDerivationMethod::PasswordBased) {
        set_pbkdf_iterations(CBF_DEFAULT_PBKDF_ITERATIONS);
    }
}

bool BinaryFileHeader::has_magic(std::string_view data) {
    return data.starts_with(Magic);
}

std::size_t BinaryFileHeader::get_header_length(std::string_view data) {
    if (data.size() < PrefixSize || !has_magic(data)) {
        throw std::runtime_error(
                "BinaryFileHeader::get_header_length(): Not a Couchbase "
                "Binary File");
    }
    const auto version = static_cast<uint8_t>(data[Magic.size()]);
    if (version != CBF_VERSION) {
        throw std::runtime_error(
                fmt::format("BinaryFileHeader::get_header_length(): "
                            "Unsupported version {}",
                            version));
    }
    return (static_cast<std::size_t>(
                    static_cast<uint8_t>(data[Magic.size() + 1]))
            << 8) |
           static_cast<uint8_t>(data[Magic.size() + 2]);
}

BinaryFileHeader BinaryFileHeader::parse(std::string_view data) {
    const auto header_length = get_header_length(data);
    if (header_length != data.size()) {
        throw std::runtime_error(fmt::format(
                "BinaryFileHeader::parse(): Header length ({}) does not "
                "match the provided data ({})",
                header_length,
                data.size()));
    }

    std::string_view remaining = data.substr(PrefixSize);
    auto next_byte = [&remaining](std::string_view field) -> uint8_t {
        if (remaining.empty()) {
            throw std::runtime_error(fmt::format(
                    "BinaryFileHeader::parse(): Header too short to contain "
                    "{}",
                    field));
        }
        const auto ret = static_cast<uint8_t>(remaining.front());
        remaining.remove_prefix(1);
        return ret;
    };
    auto next_bytes = [&remaining](std::size_t size,
                                   std::string_view field) -> std::string {
        if (remaining.size() < size) {
            throw std::runtime_error(fmt::format(
                    "BinaryFileHeader::parse(): Header too short to contain "
                    "{}",
                    field));
        }
        std::string ret{remaining.substr(0, size)};
        remaining.remove_prefix(size);
        return ret;
    };

    BinaryFileHeader header;
    const auto compression = next_byte("compression");
    if (compression > static_cast<uint8_t>(Compression::BZIP2)) {
        throw std::runtime_error(
                fmt::format("BinaryFileHeader::parse(): Unknown compression {}",
                            compression));
    }
    header.compression = static_cast<Compression>(compression);

    const auto encryption = next_byte("encryption");
    switch (static_cast<Encryption>(encryption)) {
    case Encryption::None: {
        header.encryption = Encryption::None;
        const auto checksum = next_byte("checksum type");
        if (checksum != static_cast<uint8_t>(Checksum::CRC32C) &&
            checksum != static_cast<uint8_t>(Checksum::CRC32)) {
            throw std::runtime_error(fmt::format(
                    "BinaryFileHeader::parse(): Unknown checksum type {}",
                    checksum));
        }
        header.checksum = static_cast<Checksum>(checksum);
        break;
    }
    case Encryption::AES_256_GCM: {
        header.encryption = Encryption::AES_256_GCM;
        const auto kdf = next_byte("key derivation");
        if (kdf > static_cast<uint8_t>(KeyDerivationMethod::PasswordBased)) {
            throw std::runtime_error(fmt::format(
                    "BinaryFileHeader::parse(): Unknown key derivation {}",
                    kdf));
        }
        header.key_derivation = static_cast<KeyDerivationMethod>(kdf);
        if (header.key_derivation == KeyDerivationMethod::PasswordBased) {
            header.pbkdf_iterations = next_byte("iterations");
            if (header.pbkdf_iterations == 0) {
                throw std::runtime_error(
                        "BinaryFileHeader::parse(): Invalid iteration count "
                        "0");
            }
        }
        const auto id_len = next_byte("id len");
        if (id_len == 0) {
            throw std::runtime_error(
                    "BinaryFileHeader::parse(): The key id can't be empty");
        }
        header.id = next_bytes(id_len, "id");
        const auto salt_len = next_byte("salt len");
        if (header.key_derivation == KeyDerivationMethod::NoDerivation) {
            if (salt_len != 0) {
                throw std::runtime_error(
                        "BinaryFileHeader::parse(): Salt must be empty when "
                        "no key derivation is used");
            }
        } else if (salt_len < MinimumSaltLength) {
            throw std::runtime_error(fmt::format(
                    "BinaryFileHeader::parse(): Salt length ({}) is less "
                    "than the minimum ({})",
                    salt_len,
                    MinimumSaltLength));
        }
        header.salt = next_bytes(salt_len, "salt");
        break;
    }
    default:
        throw std::runtime_error(
                fmt::format("BinaryFileHeader::parse(): Unknown encryption {}",
                            encryption));
    }

    if (!remaining.empty()) {
        throw std::runtime_error(fmt::format(
                "BinaryFileHeader::parse(): Header contains {} unexpected "
                "trailing bytes",
                remaining.size()));
    }
    return header;
}

unsigned int BinaryFileHeader::get_pbkdf_iterations() const {
    return PbkdfIterationMultiplier * pbkdf_iterations;
}

unsigned int BinaryFileHeader::set_pbkdf_iterations(unsigned int target) {
    Expects(key_derivation == KeyDerivationMethod::PasswordBased);
    const auto value = std::clamp(
            (target + PbkdfIterationMultiplier - 1) / PbkdfIterationMultiplier,
            1U,
            static_cast<unsigned int>(std::numeric_limits<uint8_t>::max()));
    pbkdf_iterations = gsl::narrow_cast<uint8_t>(value);
    return get_pbkdf_iterations();
}

std::string BinaryFileHeader::encode() const {
    std::string ret{Magic};
    ret.push_back(static_cast<char>(CBF_VERSION));
    // Reserve space for the header length (filled in at the end)
    ret.append(2, '\0');
    ret.push_back(static_cast<char>(compression));
    ret.push_back(static_cast<char>(encryption));
    if (encryption == Encryption::None) {
        ret.push_back(static_cast<char>(checksum));
    } else {
        ret.push_back(static_cast<char>(key_derivation));
        if (key_derivation == KeyDerivationMethod::PasswordBased) {
            ret.push_back(static_cast<char>(pbkdf_iterations));
        }
        ret.push_back(static_cast<char>(gsl::narrow<uint8_t>(id.size())));
        ret.append(id);
        ret.push_back(static_cast<char>(gsl::narrow<uint8_t>(salt.size())));
        ret.append(salt);
    }
    const auto length = gsl::narrow<uint16_t>(ret.size());
    ret[Magic.size() + 1] = static_cast<char>(length >> 8);
    ret[Magic.size() + 2] = static_cast<char>(length & 0xff);
    return ret;
}

std::string BinaryFileHeader::derive_key(const KeyDerivationKey& kdk) const {
    if (!is_encrypted()) {
        throw std::logic_error(
                "BinaryFileHeader::derive_key(): The file is not encrypted");
    }
    const auto context = std::string{CBF_KDF_CONTEXT} + salt;
    switch (key_derivation) {
    case KeyDerivationMethod::NoDerivation:
        return kdk.derivationKey;
    case KeyDerivationMethod::KeyBased:
        return deriveKey(SymmetricCipher::getKeySize(kdk.cipher),
                         kdk.derivationKey,
                         CBF_KDF_LABEL,
                         context);
    case KeyDerivationMethod::PasswordBased:
        return PBKDF2_HMAC(Algorithm::SHA256,
                           kdk.derivationKey,
                           context,
                           get_pbkdf_iterations());
    }
    throw std::invalid_argument(
            "BinaryFileHeader::derive_key(): invalid key derivation");
}

} // namespace cb::crypto
