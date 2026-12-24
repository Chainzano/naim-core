#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace naim::hostd {

// Checks names while reading a Docker save archive. Manifest and index records
// stay buffered until their names have been checked. The filter allows only
// the requested image name.
class HostdImageArchiveFilter final {
 public:
  explicit HostdImageArchiveFilter(std::string image);

  // Checks the input and optionally appends the checked records to out.
  // False after a refusal. error() gives the reason.
  bool Feed(std::string_view data, std::string* out);
  // True when the archive ended on a record boundary and nothing is held back.
  bool Complete() const;
  const std::string& error() const { return error_; }

 private:
  enum class Entry { kNone, kData, kExtension, kNames };

  bool Record(std::string_view record, std::string* out);
  bool Header(std::string_view record, std::string* out);
  void ReadExtension();
  bool CheckNames(const std::string& name, const std::string& content);
  bool Refuse(std::string reason);

  std::string image_;
  std::string pending_;
  Entry entry_ = Entry::kNone;
  std::uintmax_t record_bytes_left_ = 0;
  std::uintmax_t entry_size_ = 0;
  char extension_type_ = '\0';
  std::string entry_name_;
  std::string held_;
  std::string next_name_;
  std::uintmax_t next_size_ = 0;
  bool has_next_size_ = false;
  std::string error_;
};

}  // namespace naim::hostd
