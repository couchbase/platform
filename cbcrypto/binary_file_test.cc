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
#include <cbcrypto/common.h>
#include <cbcrypto/file_reader.h>
#include <cbcrypto/file_writer.h>
#include <folly/portability/GTest.h>
#include <gsl/gsl-lite.hpp>
#include <platform/cb_time.h>
#include <platform/dirutils.h>
#include <platform/socket.h>
#include <zlib.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <thread>

using namespace cb::crypto;
using namespace std::string_view_literals;
using namespace std::string_literals;

/**
 * Build a header from the provided fields following the fixed part of the
 * header (magic, version and header length), and set the header length
 * to the total size
 */
static std::string make_header(std::string_view fields, uint8_t version = 0) {
    std::string ret{BinaryFileHeader::Magic};
    ret.push_back(static_cast<char>(version));
    const auto length = BinaryFileHeader::PrefixSize + fields.size();
    ret.push_back(static_cast<char>(length >> 8));
    ret.push_back(static_cast<char>(length & 0xff));
    ret.append(fields);
    return ret;
}

/**
 * Compress the data as a new zlib stream
 *
 * @param data The data to compress
 * @param flush Z_FINISH to complete the stream, or Z_SYNC_FLUSH to leave
 *              it unfinished
 * @return The compressed data
 */
static std::string deflate_zlib_stream(std::string_view data, int flush) {
    z_stream zstream = {};
    Expects(deflateInit(&zstream, Z_DEFAULT_COMPRESSION) == Z_OK);
    // deflateBound() doesn't include the marker added by Z_SYNC_FLUSH
    std::string ret(
            deflateBound(&zstream, gsl::narrow<uLong>(data.size())) + 16, '\0');
    zstream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
    zstream.avail_in = gsl::narrow<uInt>(data.size());
    zstream.next_out = reinterpret_cast<Bytef*>(ret.data());
    zstream.avail_out = gsl::narrow<uInt>(ret.size());
    const auto rc = deflate(&zstream, flush);
    deflateEnd(&zstream);
    Expects(rc == (flush == Z_FINISH ? Z_STREAM_END : Z_OK));
    ret.resize(ret.size() - zstream.avail_out);
    return ret;
}

/** The salt used in the password based example in BinaryFileFormat.md */
static const std::string ExampleSalt =
        "\x8f\xc0\xce\x3d\xe7\x3e\x4f\x9d\x95\xaa\xc7\x39\x2c\x15\x90\x5d"s;

/** The unencrypted example in BinaryFileFormat.md */
TEST(BinaryFileHeaderTest, UnencryptedExample) {
    const auto expected = make_header("\x04\x00\x01"sv);
    ASSERT_EQ(29, expected.size());

    BinaryFileHeader header(Compression::ZSTD, Checksum::CRC32C);
    EXPECT_EQ(expected, header.encode());

    const auto parsed = BinaryFileHeader::parse(expected);
    EXPECT_FALSE(parsed.is_encrypted());
    EXPECT_EQ(Encryption::None, parsed.get_encryption());
    EXPECT_EQ(Compression::ZSTD, parsed.get_compression());
    EXPECT_EQ(Checksum::CRC32C, parsed.get_checksum());
    EXPECT_EQ(expected, parsed.encode());
}

/** The password based example in BinaryFileFormat.md */
TEST(BinaryFileHeaderTest, PasswordExample) {
    const auto expected =
            make_header("\x00\x01\x02\x08\x08password\x10"s + ExampleSalt);
    ASSERT_EQ(56, expected.size());

    const auto parsed = BinaryFileHeader::parse(expected);
    EXPECT_TRUE(parsed.is_encrypted());
    EXPECT_EQ(Encryption::AES_256_GCM, parsed.get_encryption());
    EXPECT_EQ(Compression::None, parsed.get_compression());
    EXPECT_EQ(KeyDerivationMethod::PasswordBased, parsed.get_key_derivation());
    EXPECT_EQ(8192, parsed.get_pbkdf_iterations());
    EXPECT_EQ("password", parsed.get_id());
    EXPECT_EQ(ExampleSalt, parsed.get_salt());
    EXPECT_EQ(expected, parsed.encode());
}

TEST(BinaryFileHeaderTest, EncryptedHeaderFromKey) {
    auto key = KeyDerivationKey::generate();
    for (auto method : {KeyDerivationMethod::NoDerivation,
                        KeyDerivationMethod::KeyBased,
                        KeyDerivationMethod::PasswordBased}) {
        key->derivationMethod = method;
        BinaryFileHeader header(Compression::Snappy, *key);
        EXPECT_TRUE(header.is_encrypted());
        EXPECT_EQ(key->id, header.get_id());
        EXPECT_EQ(method, header.get_key_derivation());
        if (method == KeyDerivationMethod::NoDerivation) {
            EXPECT_TRUE(header.get_salt().empty());
        } else {
            EXPECT_EQ(BinaryFileHeader::DefaultSaltLength,
                      header.get_salt().size());
        }
        if (method == KeyDerivationMethod::PasswordBased) {
            EXPECT_EQ(128 * 1024, header.get_pbkdf_iterations());
        }

        const auto parsed = BinaryFileHeader::parse(header.encode());
        EXPECT_EQ(header.encode(), parsed.encode());
        EXPECT_EQ(header.derive_key(*key), parsed.derive_key(*key));
    }
}

TEST(BinaryFileHeaderTest, SaltIsRandom) {
    auto key = KeyDerivationKey::generate();
    BinaryFileHeader first(Compression::None, *key);
    BinaryFileHeader second(Compression::None, *key);
    EXPECT_NE(first.get_salt(), second.get_salt());
    EXPECT_NE(first.derive_key(*key), second.derive_key(*key));
}

TEST(BinaryFileHeaderTest, InvalidKey) {
    KeyDerivationKey unencrypted;
    EXPECT_THROW(BinaryFileHeader(Compression::None, unencrypted),
                 std::invalid_argument);

    auto key = KeyDerivationKey::generate();
    key->id.clear();
    EXPECT_THROW(BinaryFileHeader(Compression::None, *key),
                 std::invalid_argument);
    key->id = std::string(256, 'a');
    EXPECT_THROW(BinaryFileHeader(Compression::None, *key),
                 std::invalid_argument);
    key->id = std::string(255, 'a');
    BinaryFileHeader header(Compression::None, *key);
    EXPECT_EQ(key->id, BinaryFileHeader::parse(header.encode()).get_id());
}

TEST(BinaryFileHeaderTest, Iterations) {
    auto key = KeyDerivationKey::generate();
    key->derivationMethod = KeyDerivationMethod::PasswordBased;
    BinaryFileHeader header(Compression::None, *key);
    EXPECT_EQ(1024, header.set_pbkdf_iterations(0));
    EXPECT_EQ(1024, header.set_pbkdf_iterations(1));
    EXPECT_EQ(1024, header.set_pbkdf_iterations(1024));
    EXPECT_EQ(2048, header.set_pbkdf_iterations(1025));
    EXPECT_EQ(255 * 1024, header.set_pbkdf_iterations(255 * 1024));
    EXPECT_EQ(255 * 1024, header.set_pbkdf_iterations(1000000));
    EXPECT_EQ(255 * 1024, header.get_pbkdf_iterations());
    EXPECT_EQ(255 * 1024,
              BinaryFileHeader::parse(header.encode()).get_pbkdf_iterations());
}

/** The check values listed in BinaryFileFormat.md */
TEST(BinaryFileHeaderTest, ChecksumCheckValues) {
    EXPECT_EQ(0xe3069283, calculate_checksum(Checksum::CRC32C, "123456789"));
    EXPECT_EQ(0xcbf43926, calculate_checksum(Checksum::CRC32, "123456789"));
    EXPECT_EQ(0, calculate_checksum(Checksum::CRC32C, {}));
    EXPECT_EQ(0, calculate_checksum(Checksum::CRC32, {}));
}

TEST(BinaryFileHeaderTest, ParseChecksumTypes) {
    EXPECT_EQ(Checksum::CRC32C,
              BinaryFileHeader::parse(make_header("\x00\x00\x01"sv))
                      .get_checksum());
    EXPECT_EQ(Checksum::CRC32,
              BinaryFileHeader::parse(make_header("\x00\x00\x02"sv))
                      .get_checksum());
}

TEST(BinaryFileHeaderTest, HasMagic) {
    EXPECT_TRUE(BinaryFileHeader::has_magic(make_header("\x00\x00\x01"sv)));
    EXPECT_FALSE(
            BinaryFileHeader::has_magic(BinaryFileHeader::Magic.substr(0, 22)));
    EXPECT_FALSE(BinaryFileHeader::has_magic("\0Couchbase Encrypted\0"sv));
}

/** Verify that parse() rejects the provided header */
static void expect_rejected(std::string_view header, std::string_view what) {
    try {
        (void)BinaryFileHeader::parse(header);
        FAIL() << "Expected the header to be rejected: " << what;
    } catch (const std::runtime_error&) {
    }
}

TEST(BinaryFileHeaderTest, ParseRejectsInvalidHeaders) {
    expect_rejected(make_header("\x00\x00\x01"sv, 1), "unknown version");
    expect_rejected(make_header("\x06\x00\x01"sv), "unknown compression");
    expect_rejected(make_header("\x00\x02"sv), "unknown encryption");
    expect_rejected(make_header("\x00\x00\x00"sv), "no checksum");
    expect_rejected(make_header("\x00\x00\x03"sv), "unknown checksum");
    expect_rejected(make_header("\x00\x00"sv), "missing checksum");
    expect_rejected(make_header("\x00\x00\x01\x00"sv), "trailing bytes");
    expect_rejected(make_header("\x00\x01\x03\x01k\x00"sv),
                    "unknown key derivation");
    expect_rejected(make_header("\x00\x01\x00\x00\x00"sv), "empty id");
    expect_rejected(make_header("\x00\x01\x00\x02k"sv), "truncated id");
    expect_rejected(make_header("\x00\x01\x00\x01k\x01s"sv),
                    "salt without key derivation");
    expect_rejected(
            make_header("\x00\x01\x01\x01k\x0f"s + std::string(15, 's')),
            "salt too short");
    expect_rejected(
            make_header("\x00\x01\x01\x01k\x10"s + std::string(15, 's')),
            "truncated salt");
    expect_rejected(make_header("\x00\x01\x02\x00\x01k\x10"s + ExampleSalt),
                    "zero iterations");

    // The header length must match the size of the data
    auto header = make_header("\x00\x00\x01"sv);
    expect_rejected(header.substr(0, header.size() - 1), "length mismatch");
    header[BinaryFileHeader::Magic.size() + 2]++;
    expect_rejected(header, "length mismatch");

    // Not a Couchbase Binary File
    expect_rejected("\0Couchbase Encrypted\0\0\0\0\0\0\0\0"sv, "magic");
    expect_rejected(BinaryFileHeader::Magic, "too short");
}

class BinaryFileTest : public ::testing::Test {
protected:
    void SetUp() override {
        file = cb::io::mktemp("BinaryFileTest");
    }
    void TearDown() override {
        remove(file);
    }

    /** Write content to the file in two separate chunks */
    void write_file(const SharedKeyDerivationKey& key,
                    Compression compression,
                    Checksum checksum = Checksum::CRC32C) {
        auto writer = FileWriter::create_binary_file(
                key, file, 0, compression, checksum);
        EXPECT_EQ(key && key->cipher != Cipher::None, writer->is_encrypted());
        writer->write(content.substr(0, content.size() / 2));
        writer->write(content.substr(content.size() / 2));
        writer->close();
    }

    std::unique_ptr<FileReader> create_reader(
            const SharedKeyDerivationKey& key) {
        return FileReader::create(file,
                                  [&key](auto id) -> SharedKeyDerivationKey {
                                      if (key && key->id == id) {
                                          return key;
                                      }
                                      return {};
                                  });
    }

    /**
     * Write an unencrypted file (with CRC32C checksums) containing a chunk
     * for each of the provided payloads followed by the end of file marker
     */
    void write_unencrypted_file(Compression compression,
                                const std::vector<std::string>& payloads) {
        auto data = BinaryFileHeader(compression, Checksum::CRC32C).encode();
        auto append_chunk = [&data](std::string_view payload) {
            const uint32_t length = htonl(
                    gsl::narrow<uint32_t>(payload.size() + sizeof(uint32_t)));
            const uint32_t crc =
                    htonl(calculate_checksum(Checksum::CRC32C, payload));
            data.append(reinterpret_cast<const char*>(&length), sizeof(length));
            data.append(payload);
            data.append(reinterpret_cast<const char*>(&crc), sizeof(crc));
        };
        for (const auto& payload : payloads) {
            append_chunk(payload);
        }
        append_chunk({});
        cb::io::saveFile(file, data);
    }

    /** Overwrite the byte at the provided offset in the file */
    void corrupt(std::size_t offset) {
        auto data = cb::io::loadFile(file);
        ASSERT_LT(offset, data.size());
        data[offset] ^= 0x01;
        cb::io::saveFile(file, data);
    }

    std::filesystem::path file;
    const std::string content = std::string(4096, 'a') + "The end";
};

TEST_F(BinaryFileTest, UnencryptedLayout) {
    for (auto checksum : {Checksum::CRC32C, Checksum::CRC32}) {
        write_file({}, Compression::None, checksum);

        const auto data = cb::io::loadFile(file);
        const auto header =
                BinaryFileHeader(Compression::None, checksum).encode();
        ASSERT_TRUE(data.starts_with(header));
        std::string_view chunks{data};
        chunks.remove_prefix(header.size());

        // Each chunk is the length, the data and the checksum of the data
        // (all integers in network byte order). The last chunk is the end
        // of file marker (a chunk without data)
        std::string read_back;
        std::size_t empty_chunks = 0;
        while (!chunks.empty()) {
            uint32_t length;
            ASSERT_GE(chunks.size(), sizeof(length));
            std::memcpy(&length, chunks.data(), sizeof(length));
            length = ntohl(length);
            chunks.remove_prefix(sizeof(length));
            ASSERT_GE(chunks.size(), length);
            ASSERT_GE(length, sizeof(uint32_t));
            const auto payload = chunks.substr(0, length - sizeof(uint32_t));
            uint32_t stored;
            std::memcpy(
                    &stored, chunks.data() + payload.size(), sizeof(stored));
            EXPECT_EQ(calculate_checksum(checksum, payload), ntohl(stored));
            read_back.append(payload);
            chunks.remove_prefix(length);
            if (payload.empty()) {
                ++empty_chunks;
                EXPECT_TRUE(chunks.empty())
                        << "The end of file marker should be the last chunk";
            }
        }
        EXPECT_EQ(content, read_back);
        EXPECT_EQ(1, empty_chunks);
        EXPECT_TRUE(data.ends_with(std::string_view{"\0\0\0\x04\0\0\0\0", 8}));

        auto reader = create_reader({});
        EXPECT_EQ(checksum, reader->get_binary_file_header()->get_checksum());
        EXPECT_EQ(content, reader->read());
    }
}

TEST_F(BinaryFileTest, UnencryptedReadWithoutKeyLookup) {
    write_file({}, Compression::None);
    bool lookup_called = false;
    auto reader = FileReader::create(
            file, [&lookup_called](auto) -> SharedKeyDerivationKey {
                lookup_called = true;
                return {};
            });
    EXPECT_FALSE(lookup_called);
    EXPECT_FALSE(reader->is_encrypted());
    EXPECT_FALSE(reader->get_encryption_header().has_value());
    const auto header = reader->get_binary_file_header();
    ASSERT_TRUE(header.has_value());
    EXPECT_FALSE(header->is_encrypted());
    EXPECT_EQ(Checksum::CRC32C, header->get_checksum());
    EXPECT_EQ(content, reader->read());
}

/** A key using Cipher::None results in an unencrypted file */
TEST_F(BinaryFileTest, UnencryptedKey) {
    write_file(std::make_shared<KeyDerivationKey>(), Compression::None);
    auto reader = create_reader({});
    EXPECT_FALSE(reader->is_encrypted());
    EXPECT_EQ(content, reader->read());
}

TEST_F(BinaryFileTest, Encrypted) {
    std::shared_ptr<KeyDerivationKey> key = KeyDerivationKey::generate();
    for (auto method : {KeyDerivationMethod::NoDerivation,
                        KeyDerivationMethod::KeyBased,
                        KeyDerivationMethod::PasswordBased}) {
        key->derivationMethod = method;
        write_file(key, Compression::None);
        EXPECT_EQ(std::string::npos, cb::io::loadFile(file).find("The end"))
                << "The content should not be stored in plain text";

        auto reader = create_reader(key);
        EXPECT_TRUE(reader->is_encrypted());
        EXPECT_FALSE(reader->get_encryption_header().has_value());
        const auto header = reader->get_binary_file_header();
        ASSERT_TRUE(header.has_value());
        EXPECT_EQ(key->id, header->get_id());
        EXPECT_EQ(method, header->get_key_derivation());
        EXPECT_EQ(content, reader->read());

        try {
            create_reader({});
            FAIL() << "Should not be able to read the file without the key";
        } catch (const KeyNotFoundError& error) {
            EXPECT_EQ(key->id, error.keyId);
        }
    }
}

TEST_F(BinaryFileTest, Compressed) {
    SharedKeyDerivationKey key = KeyDerivationKey::generate();
    for (const auto& current : {SharedKeyDerivationKey{}, key}) {
        for (auto compression :
             {Compression::Snappy, Compression::ZLIB, Compression::GZIP}) {
            write_file(current, compression);
            EXPECT_LT(file_size(file), content.size())
                    << "Expected the content to be compressed";
            auto reader = create_reader(current);
            EXPECT_EQ(current != nullptr, reader->is_encrypted());
            // GZIP is mapped to ZLIB
            EXPECT_EQ(compression == Compression::GZIP ? Compression::ZLIB
                                                       : compression,
                      reader->get_binary_file_header()->get_compression());
            EXPECT_EQ(content, reader->read());
        }
    }
}

TEST_F(BinaryFileTest, UnsupportedCompression) {
    EXPECT_THROW(FileWriter::create_binary_file({}, file, 0, Compression::ZSTD),
                 std::runtime_error);
}

/**
 * A file without data contains the header and the end of file marker
 * (smaller than a .cef header)
 */
TEST_F(BinaryFileTest, EmptyFile) {
    auto writer = FileWriter::create_binary_file({}, file);
    writer->close();
    writer.reset();
    ASSERT_EQ(29 + 8, file_size(file));

    auto reader = create_reader({});
    ASSERT_TRUE(reader->get_binary_file_header().has_value());
    EXPECT_TRUE(reader->read().empty());
}

TEST_F(BinaryFileTest, ChecksumMismatch) {
    for (auto checksum : {Checksum::CRC32C, Checksum::CRC32}) {
        write_file({}, Compression::None, checksum);
        // Flip a bit in the data of the first chunk
        corrupt(BinaryFileHeader(Compression::None, checksum).encode().size() +
                sizeof(uint32_t));
        auto reader = create_reader({});
        EXPECT_THROW(reader->read(), std::runtime_error);
    }
}

TEST_F(BinaryFileTest, EncryptedChunkTampered) {
    SharedKeyDerivationKey key = KeyDerivationKey::generate();
    write_file(key, Compression::None);
    corrupt(file_size(file) - 1);
    auto reader = create_reader(key);
    EXPECT_THROW(reader->read(), std::runtime_error);
}

/** The header is part of the associated data for encrypted chunks */
TEST_F(BinaryFileTest, EncryptedHeaderTampered) {
    std::shared_ptr<KeyDerivationKey> key = KeyDerivationKey::generate();
    key->derivationMethod = KeyDerivationMethod::NoDerivation;
    write_file(key, Compression::None);
    // Change the compression from None to Snappy
    corrupt(BinaryFileHeader::PrefixSize);
    auto reader = create_reader(key);
    EXPECT_THROW(reader->read(), std::runtime_error);
}

TEST_F(BinaryFileTest, PartialChunk) {
    write_file({}, Compression::None);
    std::filesystem::resize_file(file, file_size(file) - 1);
    auto reader = create_reader({});
    EXPECT_THROW(reader->read(), std::underflow_error);
}

/** The end of file marker of an encrypted file is a chunk of 28 bytes */
TEST_F(BinaryFileTest, EncryptedEndOfFileMarker) {
    SharedKeyDerivationKey key = KeyDerivationKey::generate();
    write_file(key, Compression::None);
    const auto data = cb::io::loadFile(file);
    const auto marker = data.size() - sizeof(uint32_t) - 28;
    EXPECT_EQ(std::string_view("\0\0\0\x1c", 4), data.substr(marker, 4));
}

/** A file truncated at a chunk boundary is detected */
TEST_F(BinaryFileTest, MissingEndOfFileMarker) {
    SharedKeyDerivationKey key = KeyDerivationKey::generate();
    for (const auto& current : {SharedKeyDerivationKey{}, key}) {
        write_file(current, Compression::None);
        const auto marker_size =
                current ? sizeof(uint32_t) + 28 : sizeof(uint32_t) * 2;
        std::filesystem::resize_file(file, file_size(file) - marker_size);
        auto reader = create_reader(current);
        EXPECT_THROW(reader->read(), std::underflow_error);
    }
}

/** Data following the end of file marker is rejected */
TEST_F(BinaryFileTest, DataAfterEndOfFileMarker) {
    write_file({}, Compression::None);
    auto data = cb::io::loadFile(file);
    // Append a copy of the end of file marker followed by a valid chunk
    data.append(std::string_view{"\0\0\0\x04\0\0\0\0", 8});
    cb::io::saveFile(file, data);
    EXPECT_THROW(create_reader({})->read(), std::runtime_error);

    data.resize(data.size() - 8);
    const std::string_view payload = "x";
    const uint32_t length =
            htonl(gsl::narrow<uint32_t>(payload.size() + sizeof(uint32_t)));
    const uint32_t crc = htonl(calculate_checksum(Checksum::CRC32C, payload));
    data.append(reinterpret_cast<const char*>(&length), sizeof(length));
    data.append(payload);
    data.append(reinterpret_cast<const char*>(&crc), sizeof(crc));
    cb::io::saveFile(file, data);
    try {
        (void)create_reader({})->read();
        FAIL() << "Data after the end of file marker should be rejected";
    } catch (const std::underflow_error&) {
        FAIL() << "Should not be reported as truncated";
    } catch (const std::runtime_error& error) {
        EXPECT_NE(std::string_view::npos,
                  std::string_view{error.what()}.find("end of file marker"))
                << error.what();
    }
}

/** Expect reading the file to fail with an error about the zlib stream */
static void expect_zlib_stream_error(FileReader& reader,
                                     std::string_view what) {
    try {
        (void)reader.read();
        FAIL() << "Expected the read to fail with: " << what;
    } catch (const std::underflow_error& error) {
        FAIL() << "Should not be reported as truncated: " << error.what();
    } catch (const std::runtime_error& error) {
        EXPECT_NE(std::string_view::npos,
                  std::string_view{error.what()}.find(what))
                << error.what();
    }
}

/**
 * The end of file marker tells that the writer completed the file, so a
 * zlib stream which isn't finished is rejected (even if all of the data
 * was flushed)
 */
TEST_F(BinaryFileTest, ZlibStreamIncomplete) {
    write_unencrypted_file(Compression::ZLIB,
                           {deflate_zlib_stream(content, Z_SYNC_FLUSH)});
    expect_zlib_stream_error(*create_reader({}),
                             "ends before the end of the zlib stream");

    // A file without any data still contains a complete zlib stream
    write_unencrypted_file(Compression::ZLIB, {});
    expect_zlib_stream_error(*create_reader({}),
                             "ends before the end of the zlib stream");

    // The writer completes the stream for an empty file
    auto writer =
            FileWriter::create_binary_file({}, file, 0, Compression::ZLIB);
    writer->close();
    writer.reset();
    EXPECT_TRUE(create_reader({})->read().empty());
}

/** Data following the end of the zlib stream is rejected */
TEST_F(BinaryFileTest, ZlibDataAfterStreamEnd) {
    const auto stream = deflate_zlib_stream(content, Z_FINISH);
    // A second stream in its own chunk
    write_unencrypted_file(Compression::ZLIB,
                           {stream, deflate_zlib_stream("more", Z_FINISH)});
    expect_zlib_stream_error(*create_reader({}),
                             "after the end of the zlib stream");

    // Trailing data in the chunk containing the end of the stream
    write_unencrypted_file(Compression::ZLIB, {stream + "x"});
    expect_zlib_stream_error(*create_reader({}),
                             "after the end of the zlib stream");

    // The same stream without trailing data is accepted
    write_unencrypted_file(Compression::ZLIB, {stream});
    EXPECT_EQ(content, create_reader({})->read());
}

/**
 * The end of file marker is only written by an explicit close, so a file
 * which isn't closed (for instance if the writer fails or is aborted) is
 * detected as truncated
 */
TEST_F(BinaryFileTest, NotClosed) {
    SharedKeyDerivationKey key = KeyDerivationKey::generate();
    for (const auto& current : {SharedKeyDerivationKey{}, key}) {
        for (auto compression :
             {Compression::None, Compression::Snappy, Compression::ZLIB}) {
            auto writer = FileWriter::create_binary_file(
                    current, file, 8_KiB, compression);
            writer->write(content);
            writer.reset();
            auto reader = create_reader(current);
            EXPECT_THROW(reader->read(), std::underflow_error)
                    << "compression: " << format_as(compression);
        }
    }
}

/** No data may be written after the file is closed */
TEST_F(BinaryFileTest, WriteAfterClose) {
    auto writer = FileWriter::create_binary_file({}, file, 0);
    writer->close();
    EXPECT_THROW(writer->write("x"), std::logic_error);
}

/**
 * The header may be longer than the data read to detect the file format
 * (the reader must read the rest of it)
 */
TEST_F(BinaryFileTest, LongHeader) {
    std::shared_ptr<KeyDerivationKey> key = KeyDerivationKey::generate();
    key->id = std::string(255, 'k');
    write_file(key, Compression::None);
    const auto data = cb::io::loadFile(file);
    EXPECT_LT(sizeof(EncryptedFileHeader),
              BinaryFileHeader::get_header_length(data));

    auto reader = create_reader(key);
    EXPECT_EQ(key->id, reader->get_binary_file_header()->get_id());
    EXPECT_EQ(content, reader->read());

    // And a partial header is detected
    std::filesystem::resize_file(file, sizeof(EncryptedFileHeader) + 10);
    EXPECT_THROW(create_reader(key), std::underflow_error);
}

TEST_F(BinaryFileTest, PartialHeader) {
    SharedKeyDerivationKey key = KeyDerivationKey::generate();
    write_file(key, Compression::None);
    std::filesystem::resize_file(file, BinaryFileHeader::PrefixSize + 2);
    EXPECT_THROW(create_reader(key), std::underflow_error);
}

/** Couchbase Encrypted Files may still be created and read */
TEST_F(BinaryFileTest, EncryptedFileFormatStillSupported) {
    SharedKeyDerivationKey key = KeyDerivationKey::generate();
    auto writer = FileWriter::create(key, file);
    writer->write(content);
    writer->close();
    writer.reset();

    auto reader = create_reader(key);
    EXPECT_TRUE(reader->is_encrypted());
    EXPECT_TRUE(reader->get_encryption_header().has_value());
    EXPECT_FALSE(reader->get_binary_file_header().has_value());
    EXPECT_EQ(content, reader->read());
}

/** Reading a Couchbase Binary File while it is being written */
class BinaryFileTailTest : public BinaryFileTest {
protected:
    void TearDown() override {
        BinaryFileTest::TearDown();
        std::error_code ec;
        remove(complete_file, ec);
    }

    /**
     * Write a complete file to complete_file with a flush after each
     * chunk of content
     *
     * @return The content of the file
     */
    std::string write_complete_file(const SharedKeyDerivationKey& key,
                                    Compression compression) {
        auto writer = FileWriter::create_binary_file(
                key, complete_file, 0, compression);
        for (const auto& chunk : chunks) {
            writer->write(chunk);
            writer->flush();
        }
        writer->close();
        writer.reset();
        return cb::io::loadFile(complete_file);
    }

    /** Append the data to the file (the way a writer would) */
    void append(std::string_view data) {
        auto* fp = fopen(file.string().c_str(), "ab");
        ASSERT_NE(nullptr, fp);
        ASSERT_EQ(data.size(), fwrite(data.data(), 1, data.size(), fp));
        fclose(fp);
    }

    /**
     * Read the file with wait_for_next_chunk() until the end of file
     * marker is read
     */
    static std::string tail(FileReader& reader,
                            std::chrono::milliseconds timeout) {
        std::string ret;
        while (true) {
            auto chunk = reader.wait_for_next_chunk(timeout);
            if (!chunk) {
                ADD_FAILURE() << "Timed out waiting for data";
                return ret;
            }
            if (chunk->empty()) {
                return ret;
            }
            ret.append(*chunk);
        }
    }

    std::string get_content() const {
        std::string ret;
        for (const auto& chunk : chunks) {
            ret.append(chunk);
        }
        return ret;
    }

    const std::filesystem::path complete_file = file.string() + ".complete";
    const std::vector<std::string> chunks = {
            std::string(1000, 'a'), "The middle", std::string(2000, 'b')};
};

/**
 * Feed the file to the reader one byte at a time so that every possible
 * partial chunk (and partial end of file marker) is seen by the reader
 */
TEST_F(BinaryFileTailTest, ByteByByte) {
    SharedKeyDerivationKey key = KeyDerivationKey::generate();
    for (const auto& current : {SharedKeyDerivationKey{}, key}) {
        for (auto compression :
             {Compression::None, Compression::Snappy, Compression::ZLIB}) {
            SCOPED_TRACE(fmt::format("encrypted:{} compression:{}",
                                     current != nullptr,
                                     compression));
            const auto data = write_complete_file(current, compression);
            const auto header_length =
                    BinaryFileHeader::get_header_length(data);
            std::filesystem::remove(file);
            append(data.substr(0, header_length));
            auto reader = create_reader(current);

            std::string content;
            std::size_t empty_chunks = 0;
            for (std::size_t ii = header_length; ii < data.size(); ++ii) {
                append(data.substr(ii, 1));
                auto chunk = reader->wait_for_next_chunk(
                        std::chrono::milliseconds{0});
                if (chunk) {
                    if (chunk->empty()) {
                        ++empty_chunks;
                        EXPECT_EQ(data.size() - 1, ii)
                                << "The end of file marker was reported "
                                   "before the file was complete";
                    }
                    content.append(*chunk);
                }
            }
            EXPECT_EQ(1, empty_chunks);
            EXPECT_EQ(get_content(), content);
        }
    }
}

/** The data flushed by the writer is readable before the file is closed */
TEST_F(BinaryFileTailTest, Timeout) {
    SharedKeyDerivationKey key = KeyDerivationKey::generate();
    auto writer =
            FileWriter::create_binary_file(key, file, 0, Compression::ZLIB);
    auto reader = create_reader(key);
    EXPECT_FALSE(reader->wait_for_next_chunk(std::chrono::milliseconds{0}));

    writer->write("hello");
    writer->flush();
    EXPECT_EQ("hello",
              reader->wait_for_next_chunk(std::chrono::milliseconds{0}));

    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(reader->wait_for_next_chunk(std::chrono::milliseconds{50}));
    EXPECT_LE(std::chrono::milliseconds{50},
              std::chrono::steady_clock::now() - start);

    writer->close();
    EXPECT_EQ("", reader->wait_for_next_chunk(std::chrono::seconds{10}));
    // And the end of file marker is reported again
    EXPECT_EQ("", reader->wait_for_next_chunk(std::chrono::milliseconds{0}));
}

/** Read the file while another thread writes to it */
TEST_F(BinaryFileTailTest, ConcurrentWriter) {
    SharedKeyDerivationKey key = KeyDerivationKey::generate();
    auto writer =
            FileWriter::create_binary_file(key, file, 1024, Compression::ZLIB);
    auto reader = create_reader(key);

    std::string expected;
    for (int ii = 0; ii < 200; ++ii) {
        expected.append(fmt::format("This is line {}\n", ii));
    }
    std::thread thread([&writer, &expected] {
        std::string_view remaining = expected;
        while (!remaining.empty()) {
            const auto line = remaining.substr(0, remaining.find('\n') + 1);
            writer->write(line);
            writer->flush();
            remaining.remove_prefix(line.size());
            std::this_thread::sleep_for(std::chrono::microseconds{100});
        }
        writer->close();
    });
    const auto content = tail(*reader, std::chrono::seconds{30});
    thread.join();
    EXPECT_EQ(expected, content);
}

/** FileReader::create() waits for the rest of a partial header */
TEST_F(BinaryFileTailTest, PartialHeader) {
    SharedKeyDerivationKey key = KeyDerivationKey::generate();
    const auto data = write_complete_file(key, Compression::None);
    for (std::size_t length : {std::size_t{1},
                               BinaryFileHeader::Magic.size(),
                               BinaryFileHeader::PrefixSize,
                               BinaryFileHeader::get_header_length(data) - 1}) {
        SCOPED_TRACE(length);
        std::filesystem::remove(file);
        append(data.substr(0, length));
        std::thread thread([this, &data, length] {
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
            append(data.substr(length));
        });
        auto reader = FileReader::create(
                file,
                [&key](auto) -> SharedKeyDerivationKey { return key; },
                std::chrono::seconds{30});
        thread.join();
        ASSERT_TRUE(reader->get_binary_file_header().has_value());
        EXPECT_EQ(get_content(), tail(*reader, std::chrono::seconds{0}));
    }
}

/** A partial header is still an error without a wait time */
TEST_F(BinaryFileTailTest, PartialHeaderWithoutWaitTime) {
    const auto data = write_complete_file({}, Compression::None);
    for (std::size_t length = BinaryFileHeader::Magic.size();
         length < BinaryFileHeader::get_header_length(data);
         ++length) {
        SCOPED_TRACE(length);
        std::filesystem::remove(file);
        append(data.substr(0, length));
        EXPECT_THROW(create_reader({}), std::underflow_error);
    }
}

/**
 * Without a wait time a file containing only the first bytes of the magic
 * may be a plain file
 */
TEST_F(BinaryFileTailTest, PartialMagicWithoutWaitTime) {
    const auto data = write_complete_file({}, Compression::None);
    std::filesystem::remove(file);
    append(data.substr(0, BinaryFileHeader::Magic.size() - 1));
    auto reader = create_reader({});
    EXPECT_FALSE(reader->get_binary_file_header().has_value());
    EXPECT_EQ(data.substr(0, BinaryFileHeader::Magic.size() - 1),
              reader->read());
}

/** A header which is still partial when the wait time expires is reported */
TEST_F(BinaryFileTailTest, PartialHeaderWaitTimeExpires) {
    const auto data = write_complete_file({}, Compression::None);
    for (std::size_t length = 1;
         length < BinaryFileHeader::get_header_length(data);
         ++length) {
        SCOPED_TRACE(length);
        std::filesystem::remove(file);
        append(data.substr(0, length));
        EXPECT_THROW(FileReader::create(
                             file,
                             [](auto) -> SharedKeyDerivationKey { return {}; },
                             std::chrono::milliseconds{1}),
                     std::underflow_error);
    }
}

/** wait_for_next_chunk() uses cb::time::steady_clock for the timeout */
TEST_F(BinaryFileTailTest, TimeoutUsesStaticClock) {
    cb::time::StaticClockGuard guard;
    auto writer =
            FileWriter::create_binary_file({}, file, 0, Compression::None);
    auto reader = create_reader({});
    // The static clock doesn't move unless advanced, so the wait only
    // ends when the clock is advanced past the deadline
    std::thread thread([] {
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        cb::time::steady_clock::advance(std::chrono::hours{1});
    });
    EXPECT_FALSE(reader->wait_for_next_chunk(std::chrono::minutes{30}));
    thread.join();
}

TEST_F(BinaryFileTailTest, DataAfterEndOfFileMarker) {
    const auto data = write_complete_file({}, Compression::None);
    std::filesystem::remove(file);
    append(data);
    append("x");
    auto reader = create_reader({});
    try {
        (void)tail(*reader, std::chrono::seconds{0});
        FAIL() << "Data after the end of file marker should be rejected";
    } catch (const std::runtime_error& error) {
        EXPECT_NE(std::string_view::npos,
                  std::string_view{error.what()}.find("end of file marker"))
                << error.what();
    }
}

/**
 * The zlib stream must also be complete when the end of file marker is
 * read while tailing the file
 */
TEST_F(BinaryFileTailTest, ZlibStreamIncomplete) {
    write_unencrypted_file(Compression::ZLIB,
                           {deflate_zlib_stream(content, Z_SYNC_FLUSH)});
    auto reader = create_reader({});
    // All of the data was flushed, so it may be read
    EXPECT_EQ(content, reader->wait_for_next_chunk(std::chrono::seconds{0}));
    try {
        (void)reader->wait_for_next_chunk(std::chrono::seconds{0});
        FAIL() << "An incomplete zlib stream should be rejected";
    } catch (const std::runtime_error& error) {
        EXPECT_NE(std::string_view::npos,
                  std::string_view{error.what()}.find(
                          "ends before the end of the zlib stream"))
                << error.what();
    }
}

/** Only Couchbase Binary Files may be tailed */
TEST_F(BinaryFileTailTest, NotSupportedForEncryptedFileFormat) {
    SharedKeyDerivationKey key = KeyDerivationKey::generate();
    auto writer = FileWriter::create(key, file);
    writer->write(content);
    writer->close();
    writer.reset();
    auto reader = create_reader(key);
    EXPECT_THROW((void)reader->wait_for_next_chunk(std::chrono::seconds{0}),
                 std::logic_error);
}
