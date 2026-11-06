/*
 *     Copyright 2024-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

#include "encrypted_file_associated_data.h"

#include <cbcrypto/binary_file_header.h>
#include <cbcrypto/common.h>
#include <cbcrypto/encrypted_file_header.h>
#include <cbcrypto/file_reader.h>
#include <cbcrypto/symmetric.h>
#include <fcntl.h>
#include <fmt/format.h>
#include <folly/io/IOBuf.h>
#include <folly/lang/Assume.h>
#include <gsl/gsl-lite.hpp>
#include <platform/cb_time.h>
#include <platform/compress.h>
#include <platform/dirutils.h>
#include <platform/socket.h>
#include <platform/string_utilities.h>
#include <zlib.h>
#include <algorithm>
#include <chrono>
#include <thread>

#ifdef WIN32
// The UCRT declares the POSIX names open()/close()/fdopen() (folly's
// portability/Windows.h no longer suppresses them), so use them directly.
#ifndef O_BINARY
#define O_BINARY _O_BINARY
#endif
#else
#include <unistd.h>
#ifndef O_BINARY
#define O_BINARY 0
#endif
#endif

namespace cb::crypto {

std::optional<std::string> FileReader::wait_for_next_chunk(
        std::chrono::milliseconds) {
    throw std::logic_error(
            "FileReader::wait_for_next_chunk(): Only supported for Couchbase "
            "Binary Files");
}

std::string FileReader::read() {
    std::string ret;
    std::string chunk;
    while (!(chunk = nextChunk()).empty()) {
        ret.append(chunk);
    }
    return ret;
}

struct FileStreamDeleter {
    void operator()(FILE* fp) {
        fclose(fp);
    }
};
using unique_file_stream_ptr = std::unique_ptr<FILE, FileStreamDeleter>;

class FileStreamReader : public FileReader {
public:
    FileStreamReader(std::filesystem::path path, unique_file_stream_ptr stream)
        : path(std::move(path)), fp(std::move(stream)) {
        if (fseek(fp.get(), 0, SEEK_SET) == -1) {
            throw std::system_error(errno,
                                    std::system_category(),
                                    "FileReaderImpl: fseek failed");
        }
    }

    std::size_t read(std::span<uint8_t> buffer) override {
        return read(buffer.data(), buffer.size());
    }

    std::size_t read(std::span<char> buffer) {
        return read(buffer.data(), buffer.size());
    }

    std::size_t read(void* data, size_t nbytes) {
        auto nr = fread(data, sizeof(uint8_t), nbytes, fp.get());
        const auto error = ferror(fp.get());
        if (error) {
            throw std::system_error(
                    error,
                    std::system_category(),
                    fmt::format("FileStreamReader::read(): fread failed: "
                                "nbytes:{} nr:{} feof:{}",
                                nbytes,
                                nr,
                                feof(fp.get())));
        }
        return nr;
    }

    bool eof() override {
        return feof(fp.get());
    }

    /** Move to the provided offset in the file (and clear the EOF state) */
    void seek(std::size_t offset) {
#ifdef WIN32
        const auto rc =
                _fseeki64(fp.get(), gsl::narrow<__int64>(offset), SEEK_SET);
#else
        const auto rc = fseeko(fp.get(), gsl::narrow<off_t>(offset), SEEK_SET);
#endif
        if (rc != 0) {
            throw std::system_error(
                    errno,
                    std::system_category(),
                    fmt::format("FileStreamReader::seek({}): failed", offset));
        }
    }

    [[nodiscard]] bool is_encrypted() const override {
        return false;
    }

    [[nodiscard]] std::optional<EncryptedFileHeader> get_encryption_header()
            override {
        return std::nullopt;
    }

    std::string nextChunk() override {
        if (eof()) {
            return {};
        }
        std::string buffer;
        buffer.resize(ChunkSize);
        buffer.resize(read(buffer));
        return buffer;
    }

    void set_max_allowed_chunk_size(std::size_t limit) override {
        // Ignore
    }

protected:
    std::filesystem::path path;
    unique_file_stream_ptr fp;
    static constexpr std::size_t ChunkSize = 8192;
};

class GZipFileReader : public FileReader {
public:
    GZipFileReader(std::filesystem::path path_, int fd)
        : path(std::move(path_)), file(gzdopen(fd, "rb")) {
        if (!file) {
            ::close(fd);
            throw std::runtime_error(fmt::format(
                    "GZipFileReader: Failed to open file {}", path.string()));
        }
    }

    ~GZipFileReader() override {
        if (file != nullptr) {
            try {
                do_close();
            } catch (const std::exception&) {
                // Close was already called in do_close()
            }
        }
    }

    std::size_t read(std::span<uint8_t> buffer) override {
        return read(buffer.data(), buffer.size());
    }

    std::size_t read(std::span<char> buffer) {
        return read(buffer.data(), buffer.size());
    }

    std::size_t read(void* data, size_t nbytes) {
        auto nr = gzread(file, data, gsl::narrow_cast<unsigned int>(nbytes));
        if (nr == -1) {
            int error;
            const auto* message = gzerror(file, &error);

            throw std::runtime_error(
                    fmt::format("GZipFileReader::read(): gzread failed: "
                                "nbytes:{} nr:{} feof:{} message:{}",
                                nbytes,
                                nr,
                                eof(),
                                message));
        }
        return nr;
    }

    bool eof() override {
        return gzeof(file);
    }

    [[nodiscard]] bool is_encrypted() const override {
        return false;
    }

    [[nodiscard]] std::optional<EncryptedFileHeader> get_encryption_header()
            override {
        return std::nullopt;
    }

    std::string nextChunk() override {
        if (eof()) {
            return {};
        }
        std::string buffer;
        buffer.resize(ChunkSize);
        buffer.resize(read(buffer));
        return buffer;
    }

    void set_max_allowed_chunk_size(std::size_t limit) override {
        // Ignore
    }

protected:
    void do_close() {
        Expects(file);
        const auto status = gzclose(file);
        file = nullptr;
        if (status == Z_OK) {
            return;
        }

        if (status == Z_ERRNO) {
            throw std::system_error(errno,
                                    std::system_category(),
                                    "GZipFileReader: Failed to close file");
        }

        throw std::runtime_error(fmt::format(
                "GZipFileReader: Failed to close file: {}", status));
    }

    const std::filesystem::path path;
    gzFile file;
    static constexpr std::size_t ChunkSize = 8192;
};

/**
 * The ChunkedFileReader reads the chunks (a four byte length in network
 * byte order followed by the chunk data) following the file header in the
 * Couchbase Encrypted File and Couchbase Binary File formats. Subclasses
 * decode the chunk data.
 */
class ChunkedFileReader : public FileReader {
public:
    ChunkedFileReader(std::unique_ptr<FileStreamReader> underlying,
                      std::size_t header_size)
        : offset(header_size), file(std::move(underlying)) {
        std::string buffer(header_size, '\0');
        const auto nr = file->read(buffer);
        if (nr != buffer.size()) {
            throw std::system_error(
                    errno,
                    std::system_category(),
                    fmt::format("ChunkedFileReader: Partial read when trying "
                                "to read file header: read:{} eof:{}",
                                nr,
                                file->eof()));
        }
        current_chunk = folly::IOBuf::createSeparate(1024);
    }

    void set_max_allowed_chunk_size(std::size_t limit) override {
        max_allowed_chunk_size = limit;
    }

    std::size_t read(std::span<uint8_t> buffer) override {
        while (!file->eof() && (current_chunk->length() < buffer.size())) {
            do_read();
        }
        auto nbytes = std::min(current_chunk->length(), buffer.size());
        std::copy_n(current_chunk->data(), nbytes, buffer.data());
        current_chunk->trimStart(nbytes);
        return nbytes;
    }

    bool eof() override {
        return file->eof() && current_chunk->length() == 0;
    }

    std::string nextChunk() override {
        // A chunk may decode to no data (the end of file marker in a
        // Couchbase Binary File), so keep reading until there is data or
        // the end of the file is reached
        while (current_chunk->length() == 0 && !file->eof()) {
            do_read();
        }
        return take_current_chunk();
    }

protected:
    /**
     * Decode the data in a chunk
     *
     * @param chunk The chunk data (without the length field)
     * @param chunk_offset The file offset of the chunk's length field
     * @return The decoded data
     * @throws std::runtime_error if the chunk can't be decoded
     */
    virtual std::string decode(std::string chunk, std::size_t chunk_offset) = 0;

    /**
     * Called when the end of the file is reached (at a chunk boundary)
     *
     * @throws std::underflow_error if the file isn't complete
     */
    virtual void end_of_file() {
    }

    /** The result of trying to read a chunk */
    enum class ReadResult {
        /** A chunk was read and decoded */
        Chunk,
        /** The end of the file was reached at a chunk boundary */
        EndOfFile,
        /** The file ends in the middle of the chunk length */
        PartialSize,
        /** The file ends in the middle of the chunk data */
        PartialData
    };

    /**
     * Get the next chunk of data and decode it. See the Chunk section
     * in EncryptedFileFormat.md and BinaryFileFormat.md for a description
     * of the chunk layout
     */
    void do_read() {
        switch (read_chunk()) {
        case ReadResult::Chunk:
            return;
        case ReadResult::EndOfFile:
            end_of_file();
            return;
        case ReadResult::PartialSize:
            throw std::underflow_error("ChunkedFileReader: Missing Chunk size");
        case ReadResult::PartialData:
            throw std::underflow_error("ChunkedFileReader: Missing Chunk data");
        }
        folly::assume_unreachable();
    }

    /**
     * Try to read the next chunk and append the decoded data to
     * current_chunk. The file position is left after whatever was read
     * (also for a partial chunk), and offset is only moved past complete
     * chunks.
     *
     * @throws std::runtime_error if the chunk can't be decoded
     */
    ReadResult read_chunk() {
        uint32_t chunk_size;
        auto nr = file->read(&chunk_size, sizeof(uint32_t));
        if (nr == 0) {
            return ReadResult::EndOfFile;
        }
        if (nr != sizeof(uint32_t)) {
            return ReadResult::PartialSize;
        }
        chunk_size = ntohl(chunk_size);
        if (static_cast<std::size_t>(chunk_size) > max_allowed_chunk_size) {
            throw std::runtime_error(
                    fmt::format("ChunkedFileReader: Chunk size ({}) exceeds "
                                "the maximum allowed chunk size ({})",
                                chunk_size,
                                max_allowed_chunk_size));
        }

        std::string buffer;
        buffer.resize(chunk_size);
        if (file->read(buffer) != buffer.size()) {
            return ReadResult::PartialData;
        }

        auto decrypted = decode(std::move(buffer), offset);
        offset += chunk_size + sizeof(uint32_t);
        if (current_chunk->tailroom() < decrypted.size()) {
            current_chunk->reserve(0, decrypted.size());
            Expects(current_chunk->tailroom() >= decrypted.size());
        }
        std::copy_n(decrypted.data(),
                    decrypted.size(),
                    current_chunk->writableTail());
        current_chunk->append(decrypted.size());
        return ReadResult::Chunk;
    }

    /** Remove and return the data in current_chunk */
    std::string take_current_chunk() {
        std::string ret(reinterpret_cast<const char*>(current_chunk->data()),
                        current_chunk->length());
        current_chunk->trimStart(current_chunk->length());
        return ret;
    }

    std::size_t offset;
    std::unique_ptr<FileStreamReader> file;
    std::unique_ptr<folly::IOBuf> current_chunk;
    std::size_t max_allowed_chunk_size = default_max_allowed_chunk_size;
};

/** Reader for the chunks in a Couchbase Encrypted File */
class EncryptedFileReader : public ChunkedFileReader {
public:
    EncryptedFileReader(const KeyDerivationKey& kdk,
                        const EncryptedFileHeader& header_,
                        std::unique_ptr<FileStreamReader> underlying)
        : ChunkedFileReader(std::move(underlying), sizeof(EncryptedFileHeader)),
          header(header_),
          associated_data(header),
          cipher(SymmetricCipher::create(kdk.cipher, header.derive_key(kdk))) {
    }

    [[nodiscard]] bool is_encrypted() const override {
        return true;
    }

    [[nodiscard]] std::optional<EncryptedFileHeader> get_encryption_header()
            override {
        return header;
    }

protected:
    std::string decode(std::string chunk, std::size_t chunk_offset) override {
        associated_data.set_offset(chunk_offset);
        return cipher->decrypt(chunk, associated_data);
    }

    EncryptedFileHeader header;
    EncryptedFileAssociatedData associated_data;
    std::unique_ptr<SymmetricCipher> cipher;
};

/**
 * Reader for the chunks in a Couchbase Binary File. If a cipher is provided
 * the chunks are decrypted, otherwise the checksum in each chunk is verified
 */
class BinaryFileReader : public ChunkedFileReader {
public:
    BinaryFileReader(const BinaryFileHeader& header_,
                     std::unique_ptr<SymmetricCipher> cipher_,
                     std::unique_ptr<FileStreamReader> underlying)
        : ChunkedFileReader(std::move(underlying), header_.encode().size()),
          header(header_),
          associated_data(header.encode() +
                          std::string(sizeof(uint64_t), '\0')),
          cipher(std::move(cipher_)) {
        Expects(header.is_encrypted() == (cipher != nullptr));
    }

    [[nodiscard]] bool is_encrypted() const override {
        return header.is_encrypted();
    }

    [[nodiscard]] std::optional<EncryptedFileHeader> get_encryption_header()
            override {
        return std::nullopt;
    }

    [[nodiscard]] std::optional<BinaryFileHeader> get_binary_file_header()
            override {
        return header;
    }

    std::optional<std::string> wait_for_next_chunk(
            std::chrono::milliseconds timeout) override {
        const auto deadline = cb::time::steady_clock::now() + timeout;
        std::chrono::milliseconds backoff{1};
        while (current_chunk->length() == 0) {
            if (complete) {
                // Nothing may follow the end of file marker
                char byte;
                if (file->read(&byte, sizeof(byte)) != 0) {
                    throw std::runtime_error(fmt::format(
                            "BinaryFileReader: Data at offset {} after the "
                            "end of file marker",
                            offset));
                }
                file->seek(offset);
                return std::string{};
            }

            if (read_chunk() == ReadResult::Chunk) {
                continue;
            }

            // The writer hasn't written the complete chunk yet. Move back
            // to the start of the chunk (which also clears the EOF state)
            // and try again later
            file->seek(offset);
            const auto now = cb::time::steady_clock::now();
            if (now >= deadline) {
                return std::nullopt;
            }
            std::this_thread::sleep_for(std::min(
                    backoff,
                    std::chrono::ceil<std::chrono::milliseconds>(deadline -
                                                                 now)));
            backoff = std::min(backoff * 2, MaxBackoff);
        }
        return take_current_chunk();
    }

protected:
    /** The maximum time to sleep between checking for more data */
    static constexpr std::chrono::milliseconds MaxBackoff{100};

    std::string decode(std::string chunk, std::size_t chunk_offset) override {
        if (complete) {
            throw std::runtime_error(fmt::format(
                    "BinaryFileReader: Data at offset {} after the end of "
                    "file marker",
                    chunk_offset));
        }
        auto data = decode_chunk(std::move(chunk), chunk_offset);
        // Writers never write a chunk without data except for the end of
        // file marker
        complete = data.empty();
        return data;
    }

    void end_of_file() override {
        if (!complete) {
            throw std::underflow_error(
                    "BinaryFileReader: Missing end of file marker");
        }
    }

    /** Verify and decode the data in a single chunk */
    std::string decode_chunk(std::string chunk, std::size_t chunk_offset) {
        if (cipher) {
            const uint64_t value = htonll(chunk_offset);
            std::memcpy(associated_data.data() + associated_data.size() -
                                sizeof(value),
                        &value,
                        sizeof(value));
            return cipher->decrypt(chunk, associated_data);
        }

        uint32_t stored;
        if (chunk.size() < sizeof(stored)) {
            throw std::runtime_error(fmt::format(
                    "BinaryFileReader: Chunk at offset {} is too small to "
                    "contain a checksum",
                    chunk_offset));
        }
        std::memcpy(&stored,
                    chunk.data() + chunk.size() - sizeof(stored),
                    sizeof(stored));
        chunk.resize(chunk.size() - sizeof(stored));
        const auto calculated =
                calculate_checksum(header.get_checksum(), chunk);
        if (ntohl(stored) != calculated) {
            throw std::runtime_error(fmt::format(
                    "BinaryFileReader: {} mismatch for chunk at offset {}: "
                    "stored:{:#010x} calculated:{:#010x}",
                    header.get_checksum(),
                    chunk_offset,
                    ntohl(stored),
                    calculated));
        }
        return chunk;
    }

    BinaryFileHeader header;
    /** The encoded file header followed by space for the chunk offset */
    std::string associated_data;
    std::unique_ptr<SymmetricCipher> cipher;
    /** Set when the end of file marker is read */
    bool complete = false;
};

class SnappyInflateReader : public FileReader {
public:
    SnappyInflateReader(std::unique_ptr<FileReader> underlying)
        : underlying(std::move(underlying)) {
    }
    [[nodiscard]] bool is_encrypted() const override {
        return underlying->is_encrypted();
    }

    [[nodiscard]] std::optional<EncryptedFileHeader> get_encryption_header()
            override {
        return underlying->get_encryption_header();
    }

    [[nodiscard]] std::optional<BinaryFileHeader> get_binary_file_header()
            override {
        return underlying->get_binary_file_header();
    }

    void set_max_allowed_chunk_size(std::size_t limit) override {
        underlying->set_max_allowed_chunk_size(limit);
    }

    std::string nextChunk() override {
        if (eof()) {
            return {};
        }

        if (current_chunk.empty()) {
            return inflate(underlying->nextChunk());
        }
        std::string ret;
        ret.swap(current_chunk);
        return ret;
    }

    std::optional<std::string> wait_for_next_chunk(
            std::chrono::milliseconds timeout) override {
        if (!current_chunk.empty()) {
            std::string ret;
            ret.swap(current_chunk);
            return ret;
        }
        // Each chunk contains a complete Snappy block
        auto chunk = underlying->wait_for_next_chunk(timeout);
        if (!chunk || chunk->empty()) {
            return chunk;
        }
        return inflate(*chunk);
    }

    std::size_t read(std::span<uint8_t> buffer) override {
        std::size_t nr = 0;
        do {
            auto chunk = do_read(buffer);
            nr += chunk;
            buffer = buffer.subspan(chunk);
        } while (!buffer.empty() && !eof());
        return nr;
    }

    bool eof() override {
        return current_chunk.empty() && underlying->eof();
    }

protected:
    std::size_t do_read(std::span<uint8_t> buffer) {
        auto data = nextChunk();
        auto nbytes = std::min(buffer.size(), data.size());
        std::copy_n(data.data(), nbytes, buffer.data());
        if (nbytes < data.size()) {
            current_chunk = data.substr(nbytes);
        }
        return nbytes;
    }

    std::string inflate(std::string_view chunk) {
        if (chunk.empty()) {
            return {};
        }
        return cb::compression::inflateSnappy(
                chunk, std::numeric_limits<std::size_t>::max());
    }

    std::unique_ptr<FileReader> underlying;
    std::string current_chunk;
};

class ZlibInflateReader : public FileReader {
public:
    /**
     * @param underlying The reader to read the compressed data from
     * @param require_complete_stream Fail if the end of the file is
     *        reached before the end of the zlib stream, or if there is
     *        data following the end of the zlib stream (used for the
     *        Couchbase Binary File format where the end of the file is
     *        known to be the end of the data written)
     */
    ZlibInflateReader(std::unique_ptr<FileReader> underlying,
                      bool require_complete_stream = false)
        : underlying(std::move(underlying)),
          require_complete_stream(require_complete_stream) {
        std::memset(&zstream, 0, sizeof(zstream));
        if (inflateInit(&zstream) != Z_OK) {
            throw std::runtime_error("Failed to initialize zlib");
        }
        buffer.resize(1024 * 1024);
    }

    [[nodiscard]] bool is_encrypted() const override {
        return underlying->is_encrypted();
    }

    [[nodiscard]] std::optional<EncryptedFileHeader> get_encryption_header()
            override {
        return underlying->get_encryption_header();
    }

    [[nodiscard]] std::optional<BinaryFileHeader> get_binary_file_header()
            override {
        return underlying->get_binary_file_header();
    }

    void set_max_allowed_chunk_size(std::size_t limit) override {
        underlying->set_max_allowed_chunk_size(limit);
    }

    std::string nextChunk() override {
        if (eof()) {
            return {};
        }
        std::string ret;

        if (!current_chunk.empty()) {
            ret.swap(current_chunk);
            return ret;
        }

        do {
            auto chunk = underlying->nextChunk();
            if (chunk.empty()) {
                check_stream_complete();
                return {};
            }
            ret = inflate_chunk(chunk);
        } while (ret.empty());
        return ret;
    }

    std::optional<std::string> wait_for_next_chunk(
            std::chrono::milliseconds timeout) override {
        if (!current_chunk.empty()) {
            std::string ret;
            ret.swap(current_chunk);
            return ret;
        }
        const auto deadline = cb::time::steady_clock::now() + timeout;
        while (true) {
            const auto remaining =
                    std::max(std::chrono::milliseconds::zero(),
                             std::chrono::ceil<std::chrono::milliseconds>(
                                     deadline - cb::time::steady_clock::now()));
            auto chunk = underlying->wait_for_next_chunk(remaining);
            if (!chunk) {
                return chunk;
            }
            if (chunk->empty()) {
                // The end of file marker was read
                check_stream_complete();
                return chunk;
            }
            // The compressed stream is split over the chunks, so a chunk
            // may not produce any output on its own
            auto ret = inflate_chunk(*chunk);
            if (!ret.empty()) {
                return ret;
            }
        }
    }

    ~ZlibInflateReader() override {
        inflateEnd(&zstream);
    }

    std::size_t read(std::span<uint8_t> buffer) override {
        std::size_t nr = 0;
        do {
            auto chunk = do_read(buffer);
            nr += chunk;
            buffer = buffer.subspan(chunk);
        } while (!buffer.empty() && !eof());
        return nr;
    }

    bool eof() override {
        return current_chunk.empty() && underlying->eof();
    }

protected:
    std::size_t do_read(std::span<uint8_t> buffer) {
        auto data = nextChunk();
        auto nbytes = std::min(buffer.size(), data.size());
        std::copy_n(data.data(), nbytes, buffer.data());
        if (nbytes < data.size()) {
            current_chunk = data.substr(nbytes);
        }
        return nbytes;
    }

    /** Pass the (compressed) chunk to zlib and return the inflated data */
    std::string inflate_chunk(std::string_view chunk) {
        std::string ret;
        zstream.avail_in = gsl::narrow_cast<uInt>(chunk.size());
        zstream.next_in =
                reinterpret_cast<Bytef*>(const_cast<char*>(chunk.data()));
        check_not_after_stream_end();

        do {
            zstream.avail_out = gsl::narrow_cast<uInt>(buffer.size());
            zstream.next_out = buffer.data();
            // Z_BUF_ERROR is not an error; it is returned when the output
            // buffer was filled exactly by the previous call and all of the
            // input was consumed (for instance when the writer flushed the
            // stream)
            auto rc = inflate(&zstream, Z_NO_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
                throw std::runtime_error(fmt::format(
                        "ZlibInflateReader: Failed to inflate data: {} {}",
                        rc,
                        zstream.msg ? zstream.msg : ""));
            }
            auto nbytes = buffer.size() - zstream.avail_out;
            ret.append(reinterpret_cast<const char*>(buffer.data()), nbytes);
            if (rc == Z_STREAM_END) {
                stream_end = true;
                check_not_after_stream_end();
            }
        } while (zstream.avail_out == 0);
        return ret;
    }

    /**
     * Called when the end of the file is reached
     *
     * @throws std::runtime_error if a complete stream is required and the
     *         end of the zlib stream wasn't reached
     */
    void check_stream_complete() const {
        if (require_complete_stream && !stream_end) {
            throw std::runtime_error(
                    "ZlibInflateReader: The file ends before the end of the "
                    "zlib stream");
        }
    }

    /**
     * Check that there is no input left for zlib after the end of the
     * zlib stream
     *
     * @throws std::runtime_error if a complete stream is required and there
     *         is data following the end of the zlib stream
     */
    void check_not_after_stream_end() const {
        if (require_complete_stream && stream_end && zstream.avail_in != 0) {
            throw std::runtime_error(
                    "ZlibInflateReader: Data after the end of the zlib "
                    "stream");
        }
    }

    std::unique_ptr<FileReader> underlying;
    const bool require_complete_stream;
    /** Set when inflate() reports the end of the zlib stream */
    bool stream_end = false;
    z_stream zstream;
    std::vector<uint8_t> buffer;
    std::string current_chunk;
};

/**
 * Check if the provided data is the start of an incomplete Couchbase
 * Binary File header
 *
 * @param data The data read from the start of the file
 * @return The number of bytes needed to read the (rest of the) header, or 0
 *         if the data isn't an incomplete Couchbase Binary File header
 */
static std::size_t get_missing_binary_file_header_size(std::string_view data) {
    if (data.empty()) {
        return 0;
    }
    if (data.size() < BinaryFileHeader::Magic.size()) {
        return BinaryFileHeader::Magic.starts_with(data)
                       ? BinaryFileHeader::PrefixSize
                       : 0;
    }
    if (!BinaryFileHeader::has_magic(data)) {
        return 0;
    }
    if (data.size() < BinaryFileHeader::PrefixSize) {
        return BinaryFileHeader::PrefixSize;
    }
    try {
        const auto length = BinaryFileHeader::get_header_length(data);
        return data.size() < length ? length : 0;
    } catch (const std::exception&) {
        // Let the caller report the invalid header
        return 0;
    }
}

std::unique_ptr<FileReader> FileReader::create(
        const std::filesystem::path& path,
        const std::function<SharedKeyDerivationKey(std::string_view)>&
                key_lookup_function,
        std::chrono::microseconds waittime) {
    const auto timeout =
            cb::time::steady_clock::now() + std::chrono::microseconds(waittime);

    int fd;
    while ((fd = ::open(path.string().c_str(), O_RDONLY | O_BINARY)) == -1) {
        if (errno != ENOENT) {
            throw std::system_error(
                    errno,
                    std::system_category(),
                    fmt::format("Failed to open {}", path.string()));
        }
        if (waittime == std::chrono::microseconds::zero() ||
            cb::time::steady_clock::now() > timeout) {
            throw std::system_error(
                    ENOENT, std::system_category(), "Failed to check for file");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }

    if (cb::tolower(path.extension().string()) == ".gz") {
        try {
            return std::make_unique<GZipFileReader>(path, fd);
        } catch (...) {
            ::close(fd);
            throw;
        }
    }

    FILE* fp = fdopen(fd, "rb");
    if (fp == nullptr) {
        ::close(fd);
        throw std::system_error(
                errno,
                std::system_category(),
                fmt::format("Failed to open {}", path.string()));
    }

    unique_file_stream_ptr file_stream(fp);

    auto lookup_key = [&path, &key_lookup_function](std::string_view id) {
        auto kdk = key_lookup_function(id);
        if (!kdk) {
            throw KeyNotFoundError(
                    fmt::format("FileReader::create({}): Missing key {}",
                                path.string(),
                                id),
                    std::string(id));
        }
        return kdk;
    };

    // Read enough of the file to detect the file format. Note that a
    // Couchbase Binary File may be smaller than the Couchbase Encrypted
    // File header
    std::string buffer;
    auto read_start_of_file = [fp, &buffer](std::size_t size) {
        // rewind() also clears the EOF and error state left by a previous
        // read if the file is shorter than what it tried to read
        rewind(fp);
        buffer.resize(size);
        buffer.resize(fread(buffer.data(), 1, buffer.size(), fp));
    };
    read_start_of_file(sizeof(EncryptedFileHeader));

    // A Couchbase Binary File which is still being written may not
    // contain the complete header yet. Wait for the rest of it (an empty
    // file isn't waited for, as it may be a plain file)
    std::size_t needed;
    while (waittime != std::chrono::microseconds::zero() &&
           (needed = get_missing_binary_file_header_size(buffer)) != 0 &&
           cb::time::steady_clock::now() <= timeout) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
        read_start_of_file(std::max(sizeof(EncryptedFileHeader), needed));
    }

    // Report a file which is still too short to tell its header length the
    // same way as a partial header (handled below). Without a wait time
    // only a file which contains the complete magic is reported, as a plain
    // file may happen to start with the first bytes of the magic.
    if (buffer.size() < BinaryFileHeader::PrefixSize &&
        get_missing_binary_file_header_size(buffer) != 0 &&
        (waittime != std::chrono::microseconds::zero() ||
         BinaryFileHeader::has_magic(buffer))) {
        throw std::underflow_error(fmt::format(
                "FileReader::create({}): Partial Couchbase Binary File header",
                path.string()));
    }

    std::unique_ptr<FileReader> reader;
    Compression compression = Compression::None;
    const bool binary_file = BinaryFileHeader::has_magic(buffer);
    if (binary_file) {
        const auto header_length = BinaryFileHeader::get_header_length(buffer);
        if (buffer.size() < header_length) {
            // The header is longer than what was read above
            read_start_of_file(header_length);
            if (buffer.size() != header_length) {
                throw std::underflow_error(fmt::format(
                        "FileReader::create({}): Partial Couchbase Binary "
                        "File header",
                        path.string()));
            }
        }
        const auto header = BinaryFileHeader::parse(
                std::string_view{buffer}.substr(0, header_length));
        std::unique_ptr<SymmetricCipher> cipher;
        if (header.is_encrypted()) {
            auto kdk = lookup_key(header.get_id());
            if (kdk->cipher != Cipher::AES_256_GCM) {
                throw std::runtime_error(fmt::format(
                        "FileReader::create({}): Key {} uses cipher {} but the "
                        "file is encrypted with {}",
                        path.string(),
                        header.get_id(),
                        kdk->cipher,
                        header.get_encryption()));
            }
            cipher = SymmetricCipher::create(kdk->cipher,
                                             header.derive_key(*kdk));
        }
        compression = header.get_compression();
        reader = std::make_unique<BinaryFileReader>(
                header,
                std::move(cipher),
                std::make_unique<FileStreamReader>(path,
                                                   std::move(file_stream)));
    } else {
        const auto* header =
                reinterpret_cast<const EncryptedFileHeader*>(buffer.data());
        if (buffer.size() != sizeof(EncryptedFileHeader) ||
            !header->is_encrypted()) {
            return std::make_unique<FileStreamReader>(path,
                                                      std::move(file_stream));
        }
        if (!header->is_supported()) {
            throw std::runtime_error(fmt::format(
                    "FileReader::create({}): File format not supported",
                    path.string()));
        }
        auto kdk = lookup_key(header->get_id());
        compression = header->get_compression();
        reader = std::make_unique<EncryptedFileReader>(
                *kdk,
                *header,
                std::make_unique<FileStreamReader>(path,
                                                   std::move(file_stream)));
    }

    switch (compression) {
    case Compression::None:
        return reader;
    case Compression::Snappy:
        return std::make_unique<SnappyInflateReader>(std::move(reader));
    case Compression::ZLIB:
        // The end of file marker in a Couchbase Binary File tells that the
        // writer completed the file, so the zlib stream must be complete
        return std::make_unique<ZlibInflateReader>(std::move(reader),
                                                   binary_file);
    case Compression::GZIP:
    case Compression::ZSTD:
    case Compression::BZIP2:
        break;
    }

    throw std::runtime_error(fmt::format(
            "InflateReader: Unsupported compression: {}", compression));
}

} // namespace cb::crypto
