/*
 *     Copyright 2024-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

#include "cbcrypto/file_utilities.h"
#include "cbcrypto/key_store.h"

#include <cbcrypto/common.h>
#include <cbcrypto/file_reader.h>
#include <cbcrypto/file_writer.h>
#include <fmt/format.h>
#include <folly/portability/GTest.h>
#include <nlohmann/json.hpp>
#include <platform/dirutils.h>
#include <algorithm>
#include <filesystem>
#include <fstream>

using namespace cb::crypto;
using namespace std::string_view_literals;
using namespace std::string_literals;

class FileUtilitiesTest : public ::testing::Test {
protected:
    void SetUp() override {
        keystore = {};
        keystore.setActiveKey(KeyDerivationKey::generate());
        dir = cb::io::mkdtemp("FileUtilitiesTest");
    }

    void TearDown() override {
        remove_all(dir);
    }

    void create_file(const std::string& name,
                     std::string_view content,
                     const bool encrypted = true,
                     const std::size_t max_chunk_size =
                             std::numeric_limits<std::size_t>::max()) {
        std::shared_ptr<KeyDerivationKey> key;
        if (encrypted) {
            key = KeyDerivationKey::generate();
            keystore.add(key);
        }
        // Disable buffering so that each chunk becomes its own block
        auto writer = FileWriter::create(key, dir / name, 0);
        while (!content.empty()) {
            auto chunk =
                    content.substr(0, std::min(content.size(), max_chunk_size));
            content.remove_prefix(chunk.size());
            writer->write(chunk);
        }
        writer->flush();
        writer.reset();

        files[name] = encrypted ? key->id : "";
    }

    std::filesystem::path dir;

    std::unordered_map<std::string, std::string> files;
    KeyStore keystore;
};

TEST_F(FileUtilitiesTest, findDeksInUse) {
    for (const auto& name : {"file1.cef", "file2.cef", "file3.cef"}) {
        create_file(name, "This is the content");
    }

    /// verify the files are there and the keys are different
    ASSERT_EQ(3, files.size());
    EXPECT_NE(files["file1.cef"], files["file2.cef"]);
    EXPECT_NE(files["file1.cef"], files["file3.cef"]);
    EXPECT_NE(files["file3.cef"], files["file2.cef"]);

    auto keys = findDeksInUse(
            dir,
            [](const std::filesystem::path& p) {
                return p.extension().string() == ".cef";
            },
            [](std::string_view, const nlohmann::json&) {});
    EXPECT_EQ(3, keys.size());
    for (const auto& [file, key] : files) {
        EXPECT_EQ(1, keys.count(key)) << key << " " << file;
    }

    // Search for just a limited subset of the files
    keys = findDeksInUse(
            dir,
            [](const std::filesystem::path& p) {
                return p.filename().string() == "file1.cef";
            },
            [](std::string_view, const nlohmann::json&) {});
    EXPECT_EQ(1, keys.size());
    EXPECT_EQ(1, keys.count(files["file1.cef"]));

    // Ensure that we call the error callback for a non-existing directory (
    // or other errors from traversing the directory)
    bool error = false;
    keys = findDeksInUse(
            dir / "no-such-directory",
            [](const std::filesystem::path&) { return true; },
            [&error](auto message, const auto& json) {
                EXPECT_EQ("Error occurred while traversing directory", message);
                EXPECT_TRUE(json.contains("error")) << json.dump();
                error = true;
            });
    EXPECT_TRUE(error) << "Error callback not called";
    EXPECT_TRUE(keys.empty());
}

TEST_F(FileUtilitiesTest, rewriteUnencryptedToEncrypted) {
    create_file("file.txt", "This is the content", false);

    maybeRewriteFiles(
            dir,
            [](const auto& path, auto) {
                return path.filename().string() == "file.txt";
            },
            keystore.getActiveKey(),
            [this](auto id) { return keystore.lookup(id); },
            [](std::string_view, const nlohmann::json&) {});

    auto file = dir / "file.txt";
    EXPECT_FALSE(std::filesystem::exists(file));
    file = dir / "file.cef";
    EXPECT_TRUE(std::filesystem::exists(file));

    const auto reader = FileReader::create(
            file, [this](auto id) { return keystore.lookup(id); });
    EXPECT_TRUE(reader->is_encrypted());
    EXPECT_EQ("This is the content", reader->read());
}

TEST_F(FileUtilitiesTest, rewriteEncryptedToUnencrypted) {
    create_file("file.cef", "This is the content");
    maybeRewriteFiles(
            dir,
            [](const auto& path, auto) {
                return path.filename().string() == "file.cef";
            },
            {},
            [this](auto id) { return keystore.lookup(id); },
            [](std::string_view, const nlohmann::json&) {});

    auto file = dir / "file.cef";
    EXPECT_FALSE(std::filesystem::exists(file));
    file = dir / "file.txt";
    EXPECT_TRUE(std::filesystem::exists(file));

    const auto reader = FileReader::create(
            file, [this](auto id) { return keystore.lookup(id); });
    EXPECT_FALSE(reader->is_encrypted());
    EXPECT_EQ("This is the content", reader->read());
}

/// A Couchbase Binary File keeps its name (and compression) when it is
/// rewritten between the encrypted and unencrypted form
TEST_F(FileUtilitiesTest, rewriteBinaryFile) {
    const auto file = dir / "file.cbf";
    auto writer =
            FileWriter::create_binary_file({}, file, 0, Compression::Snappy);
    writer->write("This is the content");
    writer->close();
    writer.reset();

    const auto lookup = [this](auto id) { return keystore.lookup(id); };
    const auto filter = [](const std::filesystem::path& path) {
        return path.extension() == ".cbf";
    };
    const auto no_error = [](std::string_view, const nlohmann::json&) {};
    EXPECT_TRUE(findDeksInUse(dir, filter, no_error).empty());

    // Encrypt the file
    std::string seen_key = "not called";
    maybeRewriteFiles(
            dir,
            [&seen_key](const auto& path, auto key) {
                seen_key = key;
                return true;
            },
            keystore.getActiveKey(),
            lookup,
            no_error);
    EXPECT_EQ("", seen_key);
    ASSERT_EQ(1,
              std::distance(std::filesystem::directory_iterator(dir),
                            std::filesystem::directory_iterator()));
    auto reader = FileReader::create(file, lookup);
    EXPECT_TRUE(reader->is_encrypted());
    EXPECT_EQ(Compression::Snappy,
              reader->get_binary_file_header()->get_compression());
    EXPECT_EQ("This is the content", reader->read());
    reader.reset();

    const auto deks = findDeksInUse(dir, filter, no_error);
    ASSERT_EQ(1, deks.size());
    EXPECT_EQ(keystore.getActiveKey()->id, *deks.begin());

    // And decrypt it again
    maybeRewriteFiles(
            dir,
            [&seen_key](const auto& path, auto key) {
                seen_key = key;
                return true;
            },
            {},
            lookup,
            no_error);
    EXPECT_EQ(keystore.getActiveKey()->id, seen_key);
    ASSERT_EQ(1,
              std::distance(std::filesystem::directory_iterator(dir),
                            std::filesystem::directory_iterator()));
    reader = FileReader::create(file, lookup);
    EXPECT_FALSE(reader->is_encrypted());
    EXPECT_EQ(Compression::Snappy,
              reader->get_binary_file_header()->get_compression());
    EXPECT_EQ("This is the content", reader->read());
    EXPECT_TRUE(findDeksInUse(dir, filter, no_error).empty());
}

/// An incomplete .cbf file should not be rewritten as that would add the
/// end of file marker and make the truncated file look complete
TEST_F(FileUtilitiesTest, rewriteIncompleteBinaryFile) {
    const auto file = dir / "file.cbf";
    auto writer = FileWriter::create_binary_file({}, file, 0);
    writer->write("This is the content");
    writer->close();
    writer.reset();
    // Remove the end of file marker
    std::filesystem::resize_file(file, std::filesystem::file_size(file) - 8);
    const auto before = cb::io::loadFile(file);

    const auto lookup = [this](auto id) { return keystore.lookup(id); };
    bool error = false;
    maybeRewriteFiles(
            dir,
            [](const auto&, auto) { return true; },
            keystore.getActiveKey(),
            lookup,
            [&error](std::string_view, const nlohmann::json&) {
                error = true;
            });
    EXPECT_TRUE(error);
    ASSERT_EQ(1,
              std::distance(std::filesystem::directory_iterator(dir),
                            std::filesystem::directory_iterator()))
            << "The temporary file should be removed";
    EXPECT_EQ(before, cb::io::loadFile(file));
}

/**
 * A .cbf file truncated at any offset (including within the header) is
 * reported and left unchanged, and doesn't stop the rewrite of the other
 * files in the directory
 */
TEST_F(FileUtilitiesTest, rewriteTruncatedBinaryFile) {
    const auto file = dir / "file.cbf";
    const auto other = dir / "other.cbf";
    auto writer = FileWriter::create_binary_file({}, file, 0);
    writer->write("This is the content");
    writer->close();
    writer.reset();
    const auto data = cb::io::loadFile(file);

    const auto lookup = [this](auto id) { return keystore.lookup(id); };
    for (std::size_t length = 0; length < data.size(); ++length) {
        SCOPED_TRACE(length);
        cb::io::saveFile(file, std::string_view{data}.substr(0, length));
        cb::io::saveFile(other, data);

        std::vector<std::string> errors;
        maybeRewriteFiles(
                dir,
                [](const auto&, auto) { return true; },
                keystore.getActiveKey(),
                lookup,
                [&errors, &file](std::string_view, const nlohmann::json& json) {
                    EXPECT_EQ(file.string(), json["path"].get<std::string>());
                    errors.emplace_back(json.dump());
                });
        EXPECT_FALSE(errors.empty());
        EXPECT_EQ(2,
                  std::distance(std::filesystem::directory_iterator(dir),
                                std::filesystem::directory_iterator()))
                << "The temporary file should be removed";
        EXPECT_EQ(data.substr(0, length), cb::io::loadFile(file));
        EXPECT_TRUE(FileReader::create(other, lookup)->is_encrypted())
                << "The other file should be rewritten";
    }
}

/**
 * A .cbf file which isn't a Couchbase Binary File is reported and left
 * unchanged (rewriting it would turn it into one)
 */
TEST_F(FileUtilitiesTest, rewriteBinaryFileWithoutMagic) {
    const auto file = dir / "file.cbf";
    const std::string content(1024, 'a');
    cb::io::saveFile(file, content);

    bool error = false;
    maybeRewriteFiles(
            dir,
            [](const auto&, auto) { return true; },
            keystore.getActiveKey(),
            [this](auto id) { return keystore.lookup(id); },
            [&error](std::string_view, const nlohmann::json&) {
                error = true;
            });
    EXPECT_TRUE(error);
    EXPECT_EQ(1,
              std::distance(std::filesystem::directory_iterator(dir),
                            std::filesystem::directory_iterator()));
    EXPECT_EQ(content, cb::io::loadFile(file));
}

/// Decrypting a file with compression enabled should produce a gzip file
/// named <name><unencrypted_extension>.gz next to the original file
TEST_F(FileUtilitiesTest, rewriteEncryptedToUnencryptedCompressed) {
    create_file("file.cef", "This is the content");
    bool error = false;
    maybeRewriteFiles(
            dir,
            [](const auto& path, auto) {
                return path.filename().string() == "file.cef";
            },
            {},
            [this](auto id) { return keystore.lookup(id); },
            [&error](std::string_view message, const nlohmann::json& json) {
                ADD_FAILURE() << message << " " << json.dump();
                error = true;
            },
            ".log",
            true);
    EXPECT_FALSE(error);

    EXPECT_FALSE(std::filesystem::exists(dir / "file.cef"));
    const auto file = dir / "file.log.gz";
    ASSERT_TRUE(std::filesystem::is_regular_file(file));

    const auto reader = FileReader::create(
            file, [this](auto id) { return keystore.lookup(id); });
    EXPECT_FALSE(reader->is_encrypted());
    EXPECT_EQ("This is the content", reader->read());
}

TEST_F(FileUtilitiesTest, rewriteUsingCertainKey) {
    create_file("file1.cef", "This is the content");
    const auto key_id = files["file1.cef"];

    maybeRewriteFiles(
            dir,
            [&key_id](const auto&, auto id) { return key_id == id; },
            keystore.getActiveKey(),
            [this](auto id) { return keystore.lookup(id); },
            [](std::string_view, const nlohmann::json&) {});

    std::string requested;
    const auto reader =
            FileReader::create(dir / "file1.cef", [this, &requested](auto id) {
                requested = id;
                return keystore.lookup(id);
            });

    EXPECT_TRUE(reader->is_encrypted());
    EXPECT_EQ("This is the content", reader->read());
    EXPECT_EQ(requested, keystore.getActiveKey()->id);
}

TEST_F(FileUtilitiesTest, rewriteTruncatedFile) {
    std::string data(1024 * 1024, 'a');
    create_file("file1.cef", data, true, 1024);

    const auto filename = dir / "file1.cef";
    const auto size = file_size(filename);
    // truncate the file with a partial final block
    resize_file(filename, size - 512);

    maybeRewriteFiles(
            dir,
            [](const auto& path, auto) {
                return path.filename() == "file1.cef";
            },
            keystore.getActiveKey(),
            [this](auto id) { return keystore.lookup(id); },
            [](std::string_view, const nlohmann::json&) {});

    std::string requested;
    const auto reader =
            FileReader::create(filename, [this, &requested](auto id) {
                requested = id;
                return keystore.lookup(id);
            });

    EXPECT_TRUE(reader->is_encrypted());
    const auto content = reader->read();
    EXPECT_EQ(content.size(), data.size() - 1024);
    data.resize(data.size() - 1024);
    EXPECT_EQ(data, content);
    EXPECT_EQ(requested, keystore.getActiveKey()->id);
}

/// A missing directory means there is nothing to rewrite, and must not
/// be reported as an error
TEST_F(FileUtilitiesTest, rewriteMissingDirectory) {
    bool error_reported = false;
    EXPECT_NO_THROW(maybeRewriteFiles(
            dir / "missing",
            [](const auto&, auto) { return true; },
            keystore.getActiveKey(),
            [this](auto id) { return keystore.lookup(id); },
            [&error_reported](std::string_view, const nlohmann::json&) {
                error_reported = true;
            }));
    EXPECT_FALSE(error_reported);
}

/**
 * Get the names of all files in the test directory.
 */
static std::vector<std::string> listFiles(const std::filesystem::path& dir) {
    std::vector<std::string> ret;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        ret.emplace_back(entry.path().filename().string());
    }
    std::ranges::sort(ret);
    return ret;
}

/**
 * Rewriting an encrypted file to a compressed plain file must not leave
 * any temporary files behind.
 */
TEST_F(FileUtilitiesTest, rewriteEncryptedToCompressed) {
    create_file("file.cef", "This is the content");
    maybeRewriteFiles(
            dir,
            [](const auto& path, auto) {
                return path.filename().string() == "file.cef";
            },
            {},
            [this](auto id) { return keystore.lookup(id); },
            [](std::string_view, const nlohmann::json&) {},
            ".txt",
            true);
    EXPECT_EQ(std::vector<std::string>{"file.txt.gz"}, listFiles(dir));
    const auto reader =
            FileReader::create(dir / "file.txt.gz",
                               [this](auto id) { return keystore.lookup(id); });
    EXPECT_EQ("This is the content", reader->read());
}

/**
 * Rewriting a compressed plain file (with compression enabled) must not
 * use the file being read as the temporary file.
 */
TEST_F(FileUtilitiesTest, rewriteCompressedToCompressed) {
    {
        auto writer = FileWriter::create(
                {}, dir / "file.txt.gz", 0, Compression::GZIP);
        writer->write("This is the content");
        writer->close();
    }
    maybeRewriteFiles(
            dir,
            [](const auto&, auto) { return true; },
            {},
            [this](auto id) { return keystore.lookup(id); },
            [](std::string_view, const nlohmann::json&) {},
            ".txt",
            true);
    EXPECT_EQ(std::vector<std::string>{"file.txt.gz"}, listFiles(dir));
    const auto reader =
            FileReader::create(dir / "file.txt.gz",
                               [this](auto id) { return keystore.lookup(id); });
    EXPECT_EQ("This is the content", reader->read());
}

/**
 * If the rewrite fails the temporary file must be removed and the
 * original file left untouched.
 */
TEST_F(FileUtilitiesTest, rewriteFailureRemovesTemporaryFile) {
    std::string data(64 * 1024, 'a');
    create_file("file.cef", data, true, 1024);
    const auto filename = dir / "file.cef";
    // Corrupt a block in the middle of the file so that decryption fails
    std::string content;
    {
        std::ifstream in(filename, std::ios::binary);
        content.assign(std::istreambuf_iterator<char>(in), {});
    }
    content[content.size() / 2] ^= 0xff;
    {
        std::ofstream out(filename, std::ios::binary | std::ios::trunc);
        out.write(content.data(), content.size());
    }

    EXPECT_ANY_THROW(maybeRewriteFiles(
            dir,
            [](const auto&, auto) { return true; },
            {},
            [this](auto id) { return keystore.lookup(id); },
            [](std::string_view, const nlohmann::json&) {},
            ".txt",
            true));
    EXPECT_EQ(std::vector<std::string>{"file.cef"}, listFiles(dir));
}

/**
 * Files created by the rewrite (temporary files and the rewritten files)
 * are created in the directory being scanned and must not be picked up
 * (and rewritten again) by the same call to maybeRewriteFiles().
 */
TEST_F(FileUtilitiesTest, rewriteOnlyVisitsExistingFiles) {
    std::vector<std::string> expected;
    for (int ii = 0; ii < 100; ++ii) {
        const auto name = fmt::format("file{:03}.txt", ii);
        create_file(name, "This is the content", false);
        expected.emplace_back(name);
    }

    std::vector<std::string> visited;
    maybeRewriteFiles(
            dir,
            [&visited](const auto& path, auto) {
                visited.emplace_back(path.filename().string());
                return true;
            },
            keystore.getActiveKey(),
            [this](auto id) { return keystore.lookup(id); },
            [](std::string_view, const nlohmann::json&) {});

    std::ranges::sort(visited);
    EXPECT_EQ(expected, visited);

    std::vector<std::string> rewritten;
    for (int ii = 0; ii < 100; ++ii) {
        rewritten.emplace_back(fmt::format("file{:03}.cef", ii));
    }
    EXPECT_EQ(rewritten, listFiles(dir));
}
