#ifndef  CRAILS_MULTIPART_HPP
# define CRAILS_MULTIPART_HPP

# include <crails/http.hpp>
# include <crails/mime/multipart_scanner.hpp>
# include <cstdint>
# include <fstream>
# include <memory>
# include <string>
# include <string_view>

namespace Crails
{
  class Params;

  struct MultipartParser : private MultipartHandler
  {
    enum class Progress { More, Complete, Failed };

    // Returns false when `content_type` has no usable boundary. Files are written in `temporary_directory`.
    bool         initialize(std::string_view content_type, std::uint64_t content_length, Params&, std::string temporary_directory);
    // Complete is returned once as many bytes as announced were received and the body was valid.
    // Failed is returned as soon as it is not: failure_status() tells what to answer.
    Progress     receive(std::string_view chunk);

    bool         failed() const { return failure != HttpStatus::ok; }
    HttpStatus   failure_status() const { return failure; }
    std::uint64_t announced_size() const { return to_read; }

  private:
    void part_begin(MimeHeaders&&) override;
    void part_data(std::string_view) override;
    void part_end() override;
    void fail(HttpStatus);
    void parse(std::string_view chunk);
    bool finish();

    std::uint64_t to_read = 0;
    std::uint64_t total_read = 0;
    std::string   temporary_directory;

    Params*                           params = nullptr;
    std::unique_ptr<MultipartScanner> scanner;
    HttpStatus                        failure = HttpStatus::ok;

    // Current part
    bool          ignored = true;
    bool          is_file = false;
    std::string   field_name;
    std::string   field_value;
    std::ofstream file;
  };
}

#endif
