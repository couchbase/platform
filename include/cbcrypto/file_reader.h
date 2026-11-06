/*
 *     Copyright 2024-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

#pragma once

#include <cbcrypto/binary_file_header.h>
#include <cbcrypto/common.h>
#include <cbcrypto/encrypted_file_header.h>
#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>

namespace cb::crypto {

/**
 * The FileWriter class allows for reading to a file with or without
 * encryption (depending on the file content). The primary
 * motivation for the class is to simplify the logic in the other classes
 * which wants to read both encrypted and plain versions of the files
 * depending on the configuration.
 */
class FileReader {
public:
    /// The default maximum allowed chunk size
    static constexpr std::size_t default_max_allowed_chunk_size =
            10 * 1024 * 1024;
    /**
     * Create a new instance of the FileReader
     *
     * @param path The file to read
     * @param key_lookup_function A function to look up the named key
     * @param waittime The wait time for the file to appear (if missing),
     *                 and for the rest of the header to be written if the
     *                 file contains the start of a Couchbase Binary File
     *                 header
     * @return A new instance of the file reader
     * @throws std::runtime_error if an error occurs
     * @throws std::underflow_error if the file contains a partial Couchbase
     *         Binary File header (with a wait time this includes a file
     *         which only contains the first bytes of the magic)
     */
    static std::unique_ptr<FileReader> create(
            const std::filesystem::path& path,
            const std::function<SharedKeyDerivationKey(std::string_view)>&
                    key_lookup_function,
            std::chrono::microseconds waittime = {});

    /// Is the file being read encrypted or not
    [[nodiscard]] virtual bool is_encrypted() const = 0;

    /// Get the encryption header if the file is encrypted
    [[nodiscard]] virtual std::optional<EncryptedFileHeader>
    get_encryption_header() = 0;

    /**
     * Get the file header if the file is in the Couchbase Binary File
     * format (the file may or may not be encrypted)
     */
    [[nodiscard]] virtual std::optional<BinaryFileHeader>
    get_binary_file_header() {
        return std::nullopt;
    }

    /**
     * The file reader tries to read various length fields off the encrypted
     * file and allocate buffers of that size. To avoid trying to allocate
     * insane amounts of memory it is possible to specify a maximum limit
     *
     * @param limit the maximum limit in bytes
     */
    virtual void set_max_allowed_chunk_size(std::size_t limit) = 0;

    /**
     * Try to read the entire file in one big chunk. Note that this will
     * most likely *not* work if one tries to read an encrypted file which
     * is currently being written to due to the fact that the encrypted files
     * are chunk based, and it might hit a partial chunk.
     *
     * @return The entire file content
     * @throws std::runtime_error if an error occurs
     */
    std::string read();

    /**
     * Try to read the next chunk from the file
     *
     * @return the next chunk of data (or an empty string if there was no data)
     * @throws std::runtime_error if an error occurs
     * @throws std::underflow_error if a partial chunk is detected
     */
    virtual std::string nextChunk() = 0;

    /**
     * Wait for the next chunk of data in a file which may still be
     * written to (like "tail -f"). A partial chunk at the end of the file
     * isn't an error, but means that the writer hasn't written the rest of
     * it yet. Only supported for Couchbase Binary Files, where the end of
     * file marker tells when the writer is done. It should not be mixed
     * with the other methods to read data.
     *
     * Note that the writer must flush() the data for it to be readable
     * (when using ZLIB compression the data is passed through zlib as
     * part of flush()).
     *
     * @param timeout The maximum time to wait for more data to be written
     * @return The next chunk of data, an empty string when the end of file
     *         marker is read (the file is complete), or std::nullopt if
     *         no complete chunk was written within the timeout
     * @throws std::logic_error if the file isn't a Couchbase Binary File
     * @throws std::runtime_error if the file is invalid
     */
    [[nodiscard]] virtual std::optional<std::string> wait_for_next_chunk(
            std::chrono::milliseconds timeout);

    virtual ~FileReader() = default;

    /**
     * Try to fill the provided buffer with data from the stream and
     * return the number of bytes read.
     *
     * @param buffer The buffer to fill with data
     * @return The number of bytes read or -1 with EOF
     * @throws std::runtime_error if an error occurs
     */
    virtual std::size_t read(std::span<uint8_t> buffer) = 0;

    /// Return true when we've hit the end of the stream
    virtual bool eof() = 0;

protected:
    FileReader() = default;
};

} // namespace cb::crypto
