#include "nvs.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <type_traits>
#include <string>
#include <utility>
#include <vector>

#include "nvs_flash.h"
#include "preflash/fail.h"
#include "preflash/storage.h"
#include "preflash/trace.h"

namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxNameLength = 15;

using Blob = std::vector<uint8_t>;

// A device looks a value up by its key and its type, so a string and a blob under one key
// are two values, and so are a u8 and an i32. Each type keeps its own file; an integer's
// holds its bytes, least significant first, as the device keeps them.
enum class Kind { Blob, Str, U8, I8, U16, I16, U32, I32, U64, I64 };

constexpr Kind kKinds[] = {Kind::Blob, Kind::Str, Kind::U8,  Kind::I8,  Kind::U16,
                           Kind::I16,  Kind::U32, Kind::I32, Kind::U64, Kind::I64};

const char* extension(Kind kind) {
  switch (kind) {
    case Kind::Blob: return ".bin";
    case Kind::Str: return ".str";
    case Kind::U8: return ".u8";
    case Kind::I8: return ".i8";
    case Kind::U16: return ".u16";
    case Kind::I16: return ".i16";
    case Kind::U32: return ".u32";
    case Kind::I32: return ".i32";
    case Kind::U64: return ".u64";
    case Kind::I64: return ".i64";
  }
  return ".bin";
}

bool is_value_file(const fs::path& ext) {
  for (Kind kind : kKinds) {
    if (ext == extension(kind)) return true;
  }
  return false;
}

// A string's stored length counts its terminating null, as on a device.
constexpr size_t kMaxStrLength = 4000;

// Writes made through a handle wait here until nvs_commit; an empty optional is an erase.
struct Handle {
  std::string name;
  bool read_only;
  std::map<std::pair<Kind, std::string>, std::optional<Blob>> pending;
};

std::mutex g_mutex;
bool g_initialized = false;
uint32_t g_next_handle = 1;
std::map<uint32_t, Handle> g_handles;

fs::path root() {
  const char* state = std::getenv("PREFLASH_STATE");
  if (!state || !*state) {
    preflash_unsupported("nvs", "PREFLASH_STATE names no folder to keep saved state in");
  }
  return fs::path(state) / "nvs";
}

// Device names are case-sensitive and may hold any byte, but the host's file
// system may not be, so anything outside lower-case letters, digits, '_' and
// '-' is written as %XX.
std::string file_name(const std::string& name) {
  std::string out;
  for (unsigned char c : name) {
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
      out += static_cast<char>(c);
    } else {
      char hex[4];
      std::snprintf(hex, sizeof hex, "%%%02X", c);
      out += hex;
    }
  }
  return out;
}

// The other way from file_name.
std::string device_name(const std::string& file) {
  std::string out;
  for (size_t i = 0; i < file.size(); ++i) {
    if (file[i] == '%' && i + 2 < file.size()) {
      out += static_cast<char>(std::stoi(file.substr(i + 1, 2), nullptr, 16));
      i += 2;
    } else {
      out += file[i];
    }
  }
  return out;
}

fs::path key_path(const Handle& h, Kind kind, const std::string& key) {
  return root() / file_name(h.name) / (file_name(key) + extension(kind));
}

// Keys over the limit have their own error; a namespace over it is an invalid name.
esp_err_t check_name(const char* name, esp_err_t too_long) {
  if (!name) return ESP_ERR_INVALID_ARG;
  const std::string s(name);
  if (s.empty()) return ESP_ERR_NVS_INVALID_NAME;
  if (s.size() > kMaxNameLength) return too_long;
  return ESP_OK;
}

esp_err_t check_key(const char* key) { return check_name(key, ESP_ERR_NVS_KEY_TOO_LONG); }

// A missing file is "not found"; a file that exists but can't be read is a failure.
esp_err_t read_file(const fs::path& path, Blob& out) {
  std::error_code ec;
  const fs::file_status status = fs::status(path, ec);
  if (status.type() == fs::file_type::not_found) return ESP_ERR_NVS_NOT_FOUND;
  if (ec || status.type() != fs::file_type::regular) return ESP_FAIL;
  std::ifstream in(path, std::ios::binary);
  if (!in) return ESP_FAIL;
  out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return in.bad() ? ESP_FAIL : ESP_OK;
}

// Writes beside the target and renames, so a crash never leaves half a value.
bool write_file(const fs::path& path, const Blob& bytes) {
  const fs::path temp = path.string() + ".tmp";
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    // Values can be Wi-Fi credentials; only the user may read them.
    std::error_code perm;
    fs::permissions(temp, fs::perms::owner_read | fs::perms::owner_write, perm);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    // Closing flushes; a failed flush must not reach the rename.
    out.close();
    if (!out) return false;
  }
  std::error_code ec;
  fs::rename(temp, path, ec);
  return !ec;
}

// Values can be Wi-Fi credentials and a saved trace travels, so rows carry sizes only.
void trace_key(const Handle& h, const char* key, const char* op, const std::string& data) {
  preflash::trace::note(preflash::trace::Stream::Nvs, (h.name + "/" + key).c_str(), op, data);
}

Handle* find(nvs_handle_t handle) {
  auto it = g_handles.find(handle);
  return it == g_handles.end() ? nullptr : &it->second;
}

}  // namespace

namespace preflash {

std::vector<NvsNamespace> nvs_contents() {
  std::vector<NvsNamespace> contents;
  const char* state = std::getenv("PREFLASH_STATE");
  if (!state || !*state) return contents;
  std::lock_guard<std::mutex> lock(g_mutex);
  std::error_code ec;
  for (const auto& folder : fs::directory_iterator(fs::path(state) / "nvs", ec)) {
    if (!folder.is_directory(ec)) continue;
    NvsNamespace space{device_name(folder.path().filename().string()), {}};
    for (const auto& file : fs::directory_iterator(folder.path(), ec)) {
      const fs::path ext = file.path().extension();
      if (!is_value_file(ext)) continue;
      const uintmax_t size = file.file_size(ec);
      if (!ec) space.keys.push_back({device_name(file.path().stem().string()), size});
    }
    std::sort(space.keys.begin(), space.keys.end(),
              [](const NvsKey& a, const NvsKey& b) { return a.key < b.key; });
    contents.push_back(std::move(space));
  }
  std::sort(contents.begin(), contents.end(),
            [](const NvsNamespace& a, const NvsNamespace& b) { return a.name < b.name; });
  return contents;
}

}  // namespace preflash

extern "C" {

esp_err_t nvs_flash_init(void) {
  std::lock_guard<std::mutex> lock(g_mutex);
  std::error_code ec;
  fs::create_directories(root(), ec);
  if (ec) return ESP_FAIL;
  g_initialized = true;
  return ESP_OK;
}

esp_err_t nvs_flash_deinit(void) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_initialized) return ESP_ERR_NVS_NOT_INITIALIZED;
  g_initialized = false;
  g_handles.clear();
  return ESP_OK;
}

esp_err_t nvs_flash_erase(void) {
  std::lock_guard<std::mutex> lock(g_mutex);
  std::error_code ec;
  fs::remove_all(root(), ec);
  if (ec) return ESP_FAIL;
  // As on a device, the partition is closed and must be initialised again.
  g_initialized = false;
  g_handles.clear();
  return ESP_OK;
}

esp_err_t nvs_open(const char* name, nvs_open_mode_t mode, nvs_handle_t* out_handle) {
  if (!out_handle) return ESP_ERR_INVALID_ARG;
  if (mode != NVS_READONLY && mode != NVS_READWRITE) return ESP_ERR_INVALID_ARG;
  if (esp_err_t err = check_name(name, ESP_ERR_NVS_INVALID_NAME)) return err;
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_initialized) return ESP_ERR_NVS_NOT_INITIALIZED;
  const fs::path dir = root() / file_name(name);
  std::error_code ec;
  if (mode == NVS_READONLY) {
    if (!fs::is_directory(dir, ec)) return ESP_ERR_NVS_NOT_FOUND;
  } else {
    fs::create_directories(dir, ec);
    if (ec) return ESP_FAIL;
  }
  const uint32_t id = g_next_handle++;
  g_handles[id] = Handle{name, mode == NVS_READONLY, {}};
  *out_handle = id;
  return ESP_OK;
}

void nvs_close(nvs_handle_t handle) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_handles.erase(handle);
}

}  // extern "C"

namespace {

esp_err_t set_value(nvs_handle_t handle, Kind kind, const char* key, const uint8_t* bytes,
                    size_t length) {
  if (esp_err_t err = check_key(key)) return err;
  std::lock_guard<std::mutex> lock(g_mutex);
  Handle* h = find(handle);
  if (!h) return ESP_ERR_NVS_INVALID_HANDLE;
  if (h->read_only) return ESP_ERR_NVS_READ_ONLY;
  h->pending[{kind, key}] = length == 0 ? Blob() : Blob(bytes, bytes + length);
  if (preflash::trace::on()) trace_key(*h, key, "set", std::to_string(length) + " bytes");
  return ESP_OK;
}

esp_err_t get_value(nvs_handle_t handle, Kind kind, const char* key, void* out_value,
                    size_t* length) {
  if (!length) return ESP_ERR_INVALID_ARG;
  if (esp_err_t err = check_key(key)) return err;
  std::lock_guard<std::mutex> lock(g_mutex);
  Handle* h = find(handle);
  if (!h) return ESP_ERR_NVS_INVALID_HANDLE;
  std::optional<Blob> pending;
  Blob stored;
  if (auto it = h->pending.find({kind, key}); it != h->pending.end()) {
    pending = it->second;
    if (!pending) return ESP_ERR_NVS_NOT_FOUND;
  } else if (esp_err_t err = read_file(key_path(*h, kind, key), stored)) {
    return err;
  }
  const Blob* value = pending ? &*pending : &stored;
  // A null buffer asks only for the size, as on a device.
  if (out_value) {
    if (*length < value->size()) {
      *length = value->size();
      return ESP_ERR_NVS_INVALID_LENGTH;
    }
    std::copy(value->begin(), value->end(), static_cast<uint8_t*>(out_value));
  }
  *length = value->size();
  return ESP_OK;
}

}  // namespace

extern "C" {

esp_err_t nvs_set_blob(nvs_handle_t handle, const char* key, const void* value, size_t length) {
  if (!value && length > 0) return ESP_ERR_INVALID_ARG;
  return set_value(handle, Kind::Blob, key, static_cast<const uint8_t*>(value), length);
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char* key, void* out_value, size_t* length) {
  return get_value(handle, Kind::Blob, key, out_value, length);
}

esp_err_t nvs_set_str(nvs_handle_t handle, const char* key, const char* value) {
  if (!value) return ESP_ERR_INVALID_ARG;
  const size_t length = std::strlen(value) + 1;
  if (length > kMaxStrLength) return ESP_ERR_NVS_VALUE_TOO_LONG;
  return set_value(handle, Kind::Str, key, reinterpret_cast<const uint8_t*>(value), length);
}

esp_err_t nvs_get_str(nvs_handle_t handle, const char* key, char* out_value, size_t* length) {
  return get_value(handle, Kind::Str, key, out_value, length);
}

}  // extern "C"

namespace {

template <typename T>
esp_err_t set_integer(nvs_handle_t handle, Kind kind, const char* key, T value) {
  uint8_t bytes[sizeof(T)];
  using Bits = std::make_unsigned_t<T>;
  const Bits bits = static_cast<Bits>(value);
  for (size_t i = 0; i < sizeof(T); ++i) bytes[i] = static_cast<uint8_t>(bits >> (8 * i));
  return set_value(handle, kind, key, bytes, sizeof(T));
}

// A value of the wrong size was written by something other than this file; it reads as a
// failure rather than as a wrong number.
template <typename T>
esp_err_t get_integer(nvs_handle_t handle, Kind kind, const char* key, T* out_value) {
  if (!out_value) return ESP_ERR_INVALID_ARG;
  uint8_t bytes[sizeof(T) + 1];
  size_t length = sizeof bytes;
  if (esp_err_t err = get_value(handle, kind, key, bytes, &length)) {
    return err == ESP_ERR_NVS_INVALID_LENGTH ? ESP_FAIL : err;
  }
  if (length != sizeof(T)) return ESP_FAIL;
  using Bits = std::make_unsigned_t<T>;
  Bits bits = 0;
  for (size_t i = 0; i < sizeof(T); ++i) bits |= static_cast<Bits>(bytes[i]) << (8 * i);
  *out_value = static_cast<T>(bits);
  return ESP_OK;
}

}  // namespace

extern "C" {

#define PREFLASH_NVS_INTEGER(suffix, type, kind)                                         \
  esp_err_t nvs_set_##suffix(nvs_handle_t handle, const char* key, type value) {         \
    return set_integer<type>(handle, kind, key, value);                                  \
  }                                                                                      \
  esp_err_t nvs_get_##suffix(nvs_handle_t handle, const char* key, type* out_value) {    \
    return get_integer<type>(handle, kind, key, out_value);                              \
  }

PREFLASH_NVS_INTEGER(u8, uint8_t, Kind::U8)
PREFLASH_NVS_INTEGER(i8, int8_t, Kind::I8)
PREFLASH_NVS_INTEGER(u16, uint16_t, Kind::U16)
PREFLASH_NVS_INTEGER(i16, int16_t, Kind::I16)
PREFLASH_NVS_INTEGER(u32, uint32_t, Kind::U32)
PREFLASH_NVS_INTEGER(i32, int32_t, Kind::I32)
PREFLASH_NVS_INTEGER(u64, uint64_t, Kind::U64)
PREFLASH_NVS_INTEGER(i64, int64_t, Kind::I64)

#undef PREFLASH_NVS_INTEGER

// A device erases the key whatever its type.
esp_err_t nvs_erase_key(nvs_handle_t handle, const char* key) {
  if (esp_err_t err = check_key(key)) return err;
  std::lock_guard<std::mutex> lock(g_mutex);
  Handle* h = find(handle);
  if (!h) return ESP_ERR_NVS_INVALID_HANDLE;
  if (h->read_only) return ESP_ERR_NVS_READ_ONLY;
  bool exists = false;
  for (Kind kind : kKinds) {
    bool here = false;
    if (auto it = h->pending.find({kind, key}); it != h->pending.end()) {
      here = it->second.has_value();
    } else {
      std::error_code ec;
      here = fs::exists(key_path(*h, kind, key), ec);
    }
    if (here) {
      h->pending[{kind, key}] = std::nullopt;
      exists = true;
    }
  }
  if (!exists) return ESP_ERR_NVS_NOT_FOUND;
  if (preflash::trace::on()) trace_key(*h, key, "erase", "");
  return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle) {
  std::lock_guard<std::mutex> lock(g_mutex);
  Handle* h = find(handle);
  if (!h) return ESP_ERR_NVS_INVALID_HANDLE;
  // A device accepts a commit on a read-only handle and does nothing.
  if (h->read_only) return ESP_OK;
  const fs::path dir = root() / file_name(h->name);
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) return ESP_FAIL;
  for (const auto& [slot, value] : h->pending) {
    const fs::path path = dir / (file_name(slot.second) + extension(slot.first));
    if (value) {
      if (!write_file(path, *value)) return ESP_FAIL;
    } else {
      fs::remove(path, ec);
      if (ec) return ESP_FAIL;
    }
  }
  if (preflash::trace::on()) {
    const size_t keys = h->pending.size();
    preflash::trace::note(preflash::trace::Stream::Nvs, h->name.c_str(), "commit",
                          std::to_string(keys) + (keys == 1 ? " key" : " keys"));
  }
  h->pending.clear();
  return ESP_OK;
}

}  // extern "C"
