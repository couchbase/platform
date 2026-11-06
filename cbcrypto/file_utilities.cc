/*
 *     Copyright 2024-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

#include <cbcrypto/binary_file_header.h>
#include <cbcrypto/encrypted_file_header.h>
#include <cbcrypto/file_reader.h>
#include <cbcrypto/file_utilities.h>
#include <cbcrypto/file_writer.h>
#include <fmt/format.h>
#include <folly/ScopeGuard.h>
#include <nlohmann/json.hpp>
#include <platform/dirutils.h>

#include <fstream>
#include <optional>
#include <vector>

namespace cb::crypto {

/**
 * Get the key id from a Couchbase Binary File
 *
 * @param input The stream to read the header from (positioned at the start)
 * @param size The size of the file
 * @param binary_file true if the file must be a Couchbase Binary File (it
 *                    has the .cbf extension)
 * @return The key id (empty if the file is unencrypted), or std::nullopt if
 *         the file isn't a Couchbase Binary File (the stream is then
 *         positioned at the start again)
 * @throws std::underflow_error if the file is too small to contain the
 *         header (and is either required to be a Couchbase Binary File, or
 *         contains the magic)
 * @throws std::runtime_error if binary_file is set and the file doesn't
 *         contain the magic, or if the header is invalid
 */
static std::optional<std::string> getBinaryFileEncryptionKey(
        std::ifstream& input, uintmax_t size, bool binary_file) {
    const auto partial_header = [] {
        return std::underflow_error(
                "Couchbase Binary File is too small to contain the header");
    };
    if (size < BinaryFileHeader::PrefixSize) {
        if (!binary_file) {
            return std::nullopt;
        }
        // A truncated file (or one which the writer just created) must not
        // be read as a plain file, as rewriting it would make it look like
        // a complete Couchbase Binary File
        throw partial_header();
    }
    std::string buffer(BinaryFileHeader::PrefixSize, '\0');
    input.read(buffer.data(), buffer.size());
    if (!BinaryFileHeader::has_magic(buffer)) {
        if (binary_file) {
            throw std::runtime_error(
                    "File with .cbf extension does not have correct magic");
        }
        input.seekg(0);
        return std::nullopt;
    }
    const auto header_length = BinaryFileHeader::get_header_length(buffer);
    if (size < header_length) {
        throw partial_header();
    }
    buffer.resize(header_length);
    input.read(buffer.data() + BinaryFileHeader::PrefixSize,
               header_length - BinaryFileHeader::PrefixSize);
    const auto header = BinaryFileHeader::parse(buffer);
    if (!header.is_encrypted()) {
        return std::string{};
    }
    return std::string{header.get_id()};
}

/**
 * Get the key id used to encrypt the file
 *
 * @param path The file to inspect
 * @param binary_file true if the file must be a Couchbase Binary File (it
 *                    has the .cbf extension)
 * @return The key id, or an empty string if the file isn't encrypted
 * @throws std::exception if the file is big enough to contain a Couchbase
 *         Encrypted File header but isn't in one of the Couchbase file
 *         formats, or the header isn't supported, or if binary_file is set
 *         and the file doesn't contain a complete Couchbase Binary File
 *         header
 */
static std::string getEncryptionKey(const std::filesystem::path& path,
                                    bool binary_file = false) {
    std::array<char, sizeof(EncryptedFileHeader)> buffer;
    auto size = file_size(path);

    std::ifstream input;
    input.exceptions(std::ifstream::failbit | std::ifstream::badbit);
    input.open(path, std::ios::binary);
    auto key = getBinaryFileEncryptionKey(input, size, binary_file);
    if (key) {
        return *key;
    }

    if (size < buffer.size()) {
        // No header present
        return {};
    }

    input.read(buffer.data(), buffer.size());
    input.close();

    auto* header = reinterpret_cast<EncryptedFileHeader*>(buffer.data());
    if (!header->is_encrypted()) {
        throw std::logic_error(
                "File with .cef extension does not have correct magic");
    }

    if (!header->is_supported()) {
        throw std::logic_error("File with .cef extension is not supported");
    }
    return std::string{header->get_id()};
}

std::unordered_set<std::string> findDeksInUse(
        const std::filesystem::path& directory,
        const std::function<bool(const std::filesystem::path&)>& filefilter,
        const std::function<void(std::string_view, const nlohmann::json&)>&
                error) {
    std::unordered_set<std::string> deks;
    std::error_code ec;
    for (const auto& p : std::filesystem::directory_iterator(directory, ec)) {
        auto path = p.path();
        if (!filefilter(path)) {
            continue;
        }

        try {
            auto key = getEncryptionKey(path);
            if (!key.empty()) {
                deks.insert(key);
            }
        } catch (const std::exception& e) {
            error("Failed to get deks from",
                  {{"path", path.string()}, {"error", e.what()}});
        }
    }

    if (ec) {
        error("Error occurred while traversing directory",
              {{"path", directory.string()}, {"error", ec.message()}});
    }

    return deks;
}

void maybeRewriteFiles(
        const std::filesystem::path& directory,
        const std::function<bool(const std::filesystem::path&,
                                 std::string_view)>& filefilter,
        SharedKeyDerivationKey derivation_key,
        const std::function<SharedKeyDerivationKey(std::string_view)>&
                key_lookup_function,
        const std::function<void(std::string_view, const nlohmann::json&)>&
                error,
        std::string_view unencrypted_extension,
        bool compression) {
    std::error_code ec;
    std::filesystem::directory_iterator iterator(directory, ec);
    if (ec) {
        // A missing directory means that there is nothing to rewrite
        if (ec != std::errc::no_such_file_or_directory) {
            error("Failed to iterate directory",
                  {{"path", directory.string()}, {"error", ec.message()}});
        }
        return;
    }
    // Collect the files before rewriting any of them. The rewrite creates
    // (and renames) files in the same directory, and it is unspecified
    // whether a directory_iterator observes files added after it was
    // created (the new files could otherwise be picked up and rewritten).
    std::vector<std::filesystem::path> paths;
    for (const auto& p : iterator) {
        paths.emplace_back(p.path());
    }

    for (const auto& path : paths) {
        std::string key;
        const bool binary_file = path.extension() == ".cbf";
        if (binary_file || path.extension() == ".cef") {
            try {
                key = getEncryptionKey(path, binary_file);
            } catch (const std::exception& e) {
                error("Failed to get deks from",
                      {{"path", path.string()}, {"error", e.what()}});
                continue;
            }
        }

        if (!filefilter(path, key)) {
            continue;
        }

        auto reader = FileReader::create(path, key_lookup_function);
        // The name of the temporary file must be used as is: mktemp()
        // created the file (and its name is only unique as returned). The
        // file format is selected by the arguments to FileWriter::create()
        // and not by the file name.
        const std::filesystem::path tmpfile = cb::io::mktemp(path.string());
        std::unique_ptr<FileWriter> writer;
        auto remove_tmpfile = folly::makeGuard([&writer, &tmpfile] {
            // Close the file before removing it (required on Windows)
            writer.reset();
            std::error_code ecode;
            remove(tmpfile, ecode);
        });
        if (binary_file) {
            // A Couchbase Binary File keeps its name (and compression)
            // whether or not it is encrypted
            const auto header = reader->get_binary_file_header();
            writer = FileWriter::create_binary_file(
                    derivation_key,
                    tmpfile,
                    64 * 1024,
                    header ? header->get_compression() : Compression::None);
        } else {
            writer = FileWriter::create(
                    derivation_key,
                    tmpfile,
                    64 * 1024,
                    compression ? Compression::GZIP : Compression::None);
        }
        std::vector<uint8_t> data(8 * 1024);

        bool incomplete = false;
        while (!reader->eof()) {
            try {
                auto nr = reader->read(data);
                writer->write({reinterpret_cast<const char*>(data.data()), nr});
            } catch (const std::underflow_error&) {
                error("Partial chunk detected", {{"path", path.string()}});
                incomplete = true;
            }
        }
        if (binary_file && incomplete) {
            // Rewriting the file would add the end of file marker and make
            // a truncated file look complete. Leave it as is so that
            // readers keep detecting it (the temporary file is removed)
            continue;
        }
        writer->flush();
        writer->close();
        reader.reset();
        // The content of tmpfile was synced as part of closing the writer,
        // but the directory must be synced for the rename to be durable.
        // When the file changes name, sync before removing the original so
        // that a crash can't leave us with neither of them.
        if (binary_file) {
            rename(tmpfile, path);
            cb::io::fsyncDirectory(directory);
        } else if (derivation_key && path.extension() != ".cef") {
            auto next = path;
            next.replace_extension(".cef");
            rename(tmpfile, next);
            cb::io::fsyncDirectory(directory);
            remove(path);
        } else if (!derivation_key && path.extension() == ".cef") {
            auto next = path;
            next.replace_extension(unencrypted_extension);
            if (compression) {
                // Note: append() would add ".gz" as a path component
                next += ".gz";
            }
            rename(tmpfile, next);
            cb::io::fsyncDirectory(directory);
            remove(path);
        } else {
            rename(tmpfile, path);
            cb::io::fsyncDirectory(directory);
        }
        remove_tmpfile.dismiss();
    }
}

} // namespace cb::crypto
