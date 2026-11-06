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
#include <platform/byte_literals.h>
#include <filesystem>
#include <string_view>

namespace cb::crypto {

/**
 * The FileWriter class allows for writing to a file with or without
 * encryption (depending on if an encryption key is present). The primary
 * motivation for the class is to simplify the logic in the other classes
 * which wants to write both encrypted and plain versions of the files
 * depending on the configuration.
 */
class FileWriter {
public:
    /**
     * Create a new instance of the FileWriter
     *
     * @param kdk The key to use to write the files. If no key is present
     *            the data is written unencrypted
     * @param path The name of the file to write
     * @param buffer_size The size of the buffer used to buffer data in
     *                    memory before passing it on to the file (for both
     *                    plain and encrypted files). Use 0 to disable
     *                    buffering, in which case every chunk written is
     *                    passed directly on to the file (and for encrypted
     *                    files becomes its own encrypted block)
     * @return A new FileWriter instance
     */
    static std::unique_ptr<FileWriter> create(
            const SharedKeyDerivationKey& kdk,
            std::filesystem::path path,
            size_t buffer_size = 8_KiB,
            Compression compression = Compression::None);

    /**
     * Create a new instance of the FileWriter which encrypts data and wraps an
     * existing writer
     *
     * @param kdk The key to use to write the file
     * @param writer FileWriter to wrap with encryption
     * @param buffer_size An optional buffer size to buffer data before
     *                    encrypting and writing to disk - useful for encrypted
     *                    logfiles to avoid writing small chunks
     * @return A new FileWriter instance
     */
    static std::unique_ptr<FileWriter> wrap_with_encryption(
            const SharedKeyDerivationKey& kdk,
            std::unique_ptr<FileWriter> writer,
            size_t buffer_size = 0,
            Compression compression = Compression::None);

    /**
     * Create a new instance of the FileWriter which writes the file in the
     * Couchbase Binary File format (see BinaryFileFormat.md). Unlike
     * create() the file format is the same whether or not the file is
     * encrypted.
     *
     * @param kdk The key to use to write the file. If no key is present
     *            (or the key uses Cipher::None) the chunks are written
     *            unencrypted
     * @param path The name of the file to write
     * @param buffer_size The size of the buffer used to buffer data in
     *                    memory before it is written as a chunk. Use 0 to
     *                    disable buffering, in which case every write
     *                    becomes its own chunk
     * @param compression The compression to use (GZIP is mapped to ZLIB)
     * @param checksum The checksum to use for unencrypted chunks
     * @return A new FileWriter instance
     */
    static std::unique_ptr<FileWriter> create_binary_file(
            const SharedKeyDerivationKey& kdk,
            std::filesystem::path path,
            size_t buffer_size = 8_KiB,
            Compression compression = Compression::None,
            Checksum checksum = Checksum::CRC32C);

    /// Is the file being read encrypted or not
    [[nodiscard]] virtual bool is_encrypted() const = 0;

    /// Return the current size of the file (in bytes)
    [[nodiscard]] virtual size_t size() const = 0;

    /**
     * Write the provided chunk of data to the file
     * @param chunk The data to write
     * @throws std::runtime_error if an error occurs
     */
    virtual void write(std::string_view chunk) = 0;

    /**
     * Pass all data written so far on to the file so that it may be read
     * by a reader (compressed data is flushed through the compressor).
     * The data is not synced to disk.
     *
     * @throws std::runtime_error if an error occurs
     */
    virtual void flush() = 0;

    /**
     * Complete the file (for instance the compressed stream), sync it to
     * disk and close it. No more data can be written after this call.
     *
     * close() must be called to know that the file is complete and
     * durable. A writer destroyed without being closed tries to complete
     * the file, but any errors are ignored. The exception is a Couchbase
     * Binary File, where the end of file marker is only written by
     * close() (a file which isn't closed is detected as truncated by the
     * reader).
     *
     * @throws std::runtime_error if an error occurs
     */
    virtual void close() = 0;

    virtual ~FileWriter() = default;

protected:
    FileWriter() = default;
};

} // namespace cb::crypto
