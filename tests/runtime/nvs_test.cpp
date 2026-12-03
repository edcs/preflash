#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "nvs.h"
#include "nvs_flash.h"

namespace fs = std::filesystem;

namespace {

class Nvs : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = fs::temp_directory_path() / ("preflash_nvs_" + std::to_string(::getpid()) + "_" +
                                        ::testing::UnitTest::GetInstance()->current_test_info()->name());
    fs::remove_all(dir_);
    setenv("PREFLASH_STATE", dir_.c_str(), 1);
    ASSERT_EQ(nvs_flash_init(), ESP_OK);
  }
  void TearDown() override {
    nvs_flash_deinit();
    fs::remove_all(dir_);
  }
  fs::path dir_;
};

}  // namespace

TEST_F(Nvs, BlobRoundTripsAcrossOpen) {
  const std::vector<uint8_t> in = {1, 2, 3, 0, 255};
  nvs_handle_t h;
  ASSERT_EQ(nvs_open("ns", NVS_READWRITE, &h), ESP_OK);
  ASSERT_EQ(nvs_set_blob(h, "key", in.data(), in.size()), ESP_OK);
  ASSERT_EQ(nvs_commit(h), ESP_OK);
  nvs_close(h);

  ASSERT_EQ(nvs_open("ns", NVS_READONLY, &h), ESP_OK);
  std::vector<uint8_t> out(in.size());
  size_t size = out.size();
  ASSERT_EQ(nvs_get_blob(h, "key", out.data(), &size), ESP_OK);
  EXPECT_EQ(size, in.size());
  EXPECT_EQ(out, in);
  nvs_close(h);
  EXPECT_TRUE(fs::exists(dir_ / "nvs" / "ns" / "key.bin"));
}

TEST_F(Nvs, MissingKeyIsNotFound) {
  nvs_handle_t h;
  ASSERT_EQ(nvs_open("ns", NVS_READWRITE, &h), ESP_OK);
  size_t size = 0;
  EXPECT_EQ(nvs_get_blob(h, "nope", nullptr, &size), ESP_ERR_NVS_NOT_FOUND);
  nvs_close(h);
  EXPECT_EQ(nvs_open("never_written", NVS_READONLY, &h), ESP_ERR_NVS_NOT_FOUND);
}

TEST_F(Nvs, SizeQueryWithNullOut) {
  nvs_handle_t h;
  ASSERT_EQ(nvs_open("ns", NVS_READWRITE, &h), ESP_OK);
  const char data[7] = "abcdef";
  ASSERT_EQ(nvs_set_blob(h, "k", data, 7), ESP_OK);
  ASSERT_EQ(nvs_commit(h), ESP_OK);
  size_t size = 0;
  EXPECT_EQ(nvs_get_blob(h, "k", nullptr, &size), ESP_OK);
  EXPECT_EQ(size, 7u);
  char small[2];
  size_t small_size = sizeof small;
  EXPECT_EQ(nvs_get_blob(h, "k", small, &small_size), ESP_ERR_NVS_INVALID_LENGTH);
  EXPECT_EQ(small_size, 7u);
  nvs_close(h);
}

TEST_F(Nvs, ReadOnlyWriteFails) {
  nvs_handle_t h;
  ASSERT_EQ(nvs_open("ns", NVS_READWRITE, &h), ESP_OK);
  nvs_close(h);
  ASSERT_EQ(nvs_open("ns", NVS_READONLY, &h), ESP_OK);
  EXPECT_EQ(nvs_set_blob(h, "k", "x", 1), ESP_ERR_NVS_READ_ONLY);
  EXPECT_EQ(nvs_erase_key(h, "k"), ESP_ERR_NVS_READ_ONLY);
  EXPECT_EQ(nvs_commit(h), ESP_OK);
  nvs_close(h);
}

TEST_F(Nvs, CommitIsRequired) {
  nvs_handle_t h;
  ASSERT_EQ(nvs_open("ns", NVS_READWRITE, &h), ESP_OK);
  ASSERT_EQ(nvs_set_blob(h, "k", "x", 1), ESP_OK);
  // The writer sees its own write before the commit.
  size_t size = 0;
  EXPECT_EQ(nvs_get_blob(h, "k", nullptr, &size), ESP_OK);
  nvs_close(h);

  ASSERT_EQ(nvs_open("ns", NVS_READWRITE, &h), ESP_OK);
  EXPECT_EQ(nvs_get_blob(h, "k", nullptr, &size), ESP_ERR_NVS_NOT_FOUND);
  nvs_close(h);
}

TEST_F(Nvs, EraseKeyRemovesAfterCommit) {
  nvs_handle_t h;
  ASSERT_EQ(nvs_open("ns", NVS_READWRITE, &h), ESP_OK);
  ASSERT_EQ(nvs_set_blob(h, "k", "x", 1), ESP_OK);
  ASSERT_EQ(nvs_commit(h), ESP_OK);
  ASSERT_EQ(nvs_erase_key(h, "k"), ESP_OK);
  ASSERT_EQ(nvs_commit(h), ESP_OK);
  size_t size = 0;
  EXPECT_EQ(nvs_get_blob(h, "k", nullptr, &size), ESP_ERR_NVS_NOT_FOUND);
  EXPECT_EQ(nvs_erase_key(h, "k"), ESP_ERR_NVS_NOT_FOUND);
  nvs_close(h);
}

TEST_F(Nvs, LongOrUnsafeNamesAreRefused) {
  nvs_handle_t h;
  EXPECT_EQ(nvs_open("0123456789abcdef", NVS_READWRITE, &h), ESP_ERR_NVS_INVALID_NAME);
  EXPECT_EQ(nvs_open("", NVS_READWRITE, &h), ESP_ERR_NVS_INVALID_NAME);
  ASSERT_EQ(nvs_open("ns", NVS_READWRITE, &h), ESP_OK);
  EXPECT_EQ(nvs_set_blob(h, "0123456789abcdef", "x", 1), ESP_ERR_NVS_KEY_TOO_LONG);
  nvs_close(h);
}

TEST_F(Nvs, UnknownOpenModeIsRefused) {
  nvs_handle_t h;
  EXPECT_EQ(nvs_open("ns", static_cast<nvs_open_mode_t>(7), &h), ESP_ERR_INVALID_ARG);
}

TEST_F(Nvs, EmptyBlobWithNullBytesIsStored) {
  nvs_handle_t h;
  ASSERT_EQ(nvs_open("ns", NVS_READWRITE, &h), ESP_OK);
  ASSERT_EQ(nvs_set_blob(h, "e", nullptr, 0), ESP_OK);
  ASSERT_EQ(nvs_commit(h), ESP_OK);
  size_t size = 9;
  EXPECT_EQ(nvs_get_blob(h, "e", nullptr, &size), ESP_OK);
  EXPECT_EQ(size, 0u);
  nvs_close(h);
}

TEST_F(Nvs, UnreadableValueIsAFailureNotMissing) {
  nvs_handle_t h;
  ASSERT_EQ(nvs_open("ns", NVS_READWRITE, &h), ESP_OK);
  fs::create_directories(dir_ / "nvs" / "ns" / "k.bin");
  size_t size = 0;
  EXPECT_EQ(nvs_get_blob(h, "k", nullptr, &size), ESP_FAIL);
  EXPECT_EQ(nvs_get_blob(h, "other", nullptr, &size), ESP_ERR_NVS_NOT_FOUND);
  nvs_close(h);
}

TEST_F(Nvs, NamesAreCaseSensitiveAndMayHoldSlashes) {
  nvs_handle_t h;
  ASSERT_EQ(nvs_open("NS", NVS_READWRITE, &h), ESP_OK);
  ASSERT_EQ(nvs_set_blob(h, "Key", "a", 1), ESP_OK);
  ASSERT_EQ(nvs_set_blob(h, "key", "bb", 2), ESP_OK);
  ASSERT_EQ(nvs_set_blob(h, "../x", "c", 1), ESP_OK);
  ASSERT_EQ(nvs_commit(h), ESP_OK);
  nvs_close(h);

  size_t size = 0;
  ASSERT_EQ(nvs_open("NS", NVS_READONLY, &h), ESP_OK);
  EXPECT_EQ(nvs_get_blob(h, "Key", nullptr, &size), ESP_OK);
  EXPECT_EQ(size, 1u);
  EXPECT_EQ(nvs_get_blob(h, "key", nullptr, &size), ESP_OK);
  EXPECT_EQ(size, 2u);
  EXPECT_EQ(nvs_get_blob(h, "../x", nullptr, &size), ESP_OK);
  nvs_close(h);
  EXPECT_EQ(nvs_open("ns", NVS_READONLY, &h), ESP_ERR_NVS_NOT_FOUND);
  EXPECT_FALSE(fs::exists(dir_ / "nvs" / "x.bin"));
}

TEST_F(Nvs, EraseWipesEverything) {
  nvs_handle_t h;
  ASSERT_EQ(nvs_open("ns", NVS_READWRITE, &h), ESP_OK);
  ASSERT_EQ(nvs_set_blob(h, "k", "x", 1), ESP_OK);
  ASSERT_EQ(nvs_commit(h), ESP_OK);
  nvs_close(h);

  ASSERT_EQ(nvs_flash_deinit(), ESP_OK);
  ASSERT_EQ(nvs_flash_erase(), ESP_OK);
  EXPECT_EQ(nvs_open("ns", NVS_READONLY, &h), ESP_ERR_NVS_NOT_INITIALIZED);
  ASSERT_EQ(nvs_flash_init(), ESP_OK);
  EXPECT_EQ(nvs_open("ns", NVS_READONLY, &h), ESP_ERR_NVS_NOT_FOUND);
}

// A device writes the namespace's entry as soon as a read-write open creates it,
// so it outlives a close that never committed anything.
TEST_F(Nvs, ReadWriteOpenCreatesTheNamespaceAtOnce) {
  nvs_handle_t h;
  EXPECT_EQ(nvs_open("fresh", NVS_READONLY, &h), ESP_ERR_NVS_NOT_FOUND);
  ASSERT_EQ(nvs_open("fresh", NVS_READWRITE, &h), ESP_OK);
  nvs_close(h);

  ASSERT_EQ(nvs_open("fresh", NVS_READONLY, &h), ESP_OK);
  size_t size = 0;
  EXPECT_EQ(nvs_get_blob(h, "k", nullptr, &size), ESP_ERR_NVS_NOT_FOUND);
  nvs_close(h);
}

TEST_F(Nvs, ReadOnlyOpenOfAMissingNamespaceDoesNotCreateIt) {
  nvs_handle_t h;
  EXPECT_EQ(nvs_open("absent", NVS_READONLY, &h), ESP_ERR_NVS_NOT_FOUND);
  EXPECT_EQ(nvs_open("absent", NVS_READONLY, &h), ESP_ERR_NVS_NOT_FOUND);
  EXPECT_FALSE(fs::exists(dir_ / "nvs" / "absent"));
}

TEST_F(Nvs, StringRoundTripsWithItsNull) {
  nvs_handle_t h;
  ASSERT_EQ(nvs_open("tiles", NVS_READWRITE, &h), ESP_OK);
  size_t size = 0;
  EXPECT_EQ(nvs_get_str(h, "list", nullptr, &size), ESP_ERR_NVS_NOT_FOUND);
  ASSERT_EQ(nvs_set_str(h, "list", "[1,2]"), ESP_OK);
  ASSERT_EQ(nvs_commit(h), ESP_OK);
  nvs_close(h);

  ASSERT_EQ(nvs_open("tiles", NVS_READONLY, &h), ESP_OK);
  ASSERT_EQ(nvs_get_str(h, "list", nullptr, &size), ESP_OK);
  EXPECT_EQ(size, 6u);
  char small[3];
  size = sizeof small;
  EXPECT_EQ(nvs_get_str(h, "list", small, &size), ESP_ERR_NVS_INVALID_LENGTH);
  EXPECT_EQ(size, 6u);
  char out[16];
  size = sizeof out;
  ASSERT_EQ(nvs_get_str(h, "list", out, &size), ESP_OK);
  EXPECT_STREQ(out, "[1,2]");
  EXPECT_EQ(size, 6u);
  nvs_close(h);
}

TEST_F(Nvs, StringAndBlobUnderOneKeyAreSeparate) {
  nvs_handle_t h;
  ASSERT_EQ(nvs_open("ns", NVS_READWRITE, &h), ESP_OK);
  ASSERT_EQ(nvs_set_str(h, "key", "text"), ESP_OK);
  ASSERT_EQ(nvs_commit(h), ESP_OK);
  size_t size = 0;
  EXPECT_EQ(nvs_get_blob(h, "key", nullptr, &size), ESP_ERR_NVS_NOT_FOUND);
  const uint8_t bytes[] = {9};
  ASSERT_EQ(nvs_set_blob(h, "key", bytes, sizeof bytes), ESP_OK);
  ASSERT_EQ(nvs_commit(h), ESP_OK);
  char out[8];
  size = sizeof out;
  ASSERT_EQ(nvs_get_str(h, "key", out, &size), ESP_OK);
  EXPECT_STREQ(out, "text");

  // Erasing the key takes both, as on a device.
  ASSERT_EQ(nvs_erase_key(h, "key"), ESP_OK);
  ASSERT_EQ(nvs_commit(h), ESP_OK);
  EXPECT_EQ(nvs_get_str(h, "key", nullptr, &size), ESP_ERR_NVS_NOT_FOUND);
  EXPECT_EQ(nvs_get_blob(h, "key", nullptr, &size), ESP_ERR_NVS_NOT_FOUND);
  EXPECT_EQ(nvs_erase_key(h, "key"), ESP_ERR_NVS_NOT_FOUND);
  nvs_close(h);
}

TEST_F(Nvs, StringLimitsMatchADevice) {
  nvs_handle_t h;
  ASSERT_EQ(nvs_open("ns", NVS_READWRITE, &h), ESP_OK);
  EXPECT_EQ(nvs_set_str(h, "key", nullptr), ESP_ERR_INVALID_ARG);
  const std::string longest(3999, 'x');
  EXPECT_EQ(nvs_set_str(h, "key", longest.c_str()), ESP_OK);
  const std::string too_long(4000, 'x');
  EXPECT_EQ(nvs_set_str(h, "key", too_long.c_str()), ESP_ERR_NVS_VALUE_TOO_LONG);
  nvs_close(h);
}
