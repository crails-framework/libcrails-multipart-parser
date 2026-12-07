#include <crails/utils/random_string.hpp>
#include <crails/params.hpp>
#include <crails/logger.hpp>
#include <crails/mime/header_params.hpp>
#include <boost/algorithm/string/case_conv.hpp>
#include "multipart.hpp"

using namespace std;
using namespace Crails;

static string cgi_to_datatree_key(const string& field)
{
  string key;

  for (char c : field)
  {
    if (c == '[')
      key += '.';
    else if (c != ']')
      key += c;
  }
  return key;
}

static bool has_empty_segment(const string& key)
{
  return key.empty() || key.front() == '.' || key.back() == '.' || key.find("..") != string::npos;
}

static void store_field(Params& params, const string& field, const string& value)
{
  string key = cgi_to_datatree_key(field);

  if (key.empty())
    return ;
  if (key.back() == '.') // is array ?
  {
    key.pop_back();
    if (has_empty_segment(key))
      return ;
    if (params[key].exists())
      params[key].push_back(value);
    else
      params[key].from_vector(vector<string>({value}));
  }
  else if (!has_empty_segment(key))
    params[key] = value;
}

void MultipartParser::fail(HttpStatus status)
{
  if (failure == HttpStatus::ok)
    failure = status;
  if (file.is_open())
    file.close();
}

void MultipartParser::part_begin(MimeHeaders&& headers)
{
  HeaderValue disposition = parse_header_value(headers.get("content-disposition"));
  const string* name = disposition.param("name");
  const string* filename = disposition.param("filename");

  ignored = failed() || !name || name->empty() || boost::algorithm::to_lower_copy(disposition.value) != "form-data";
  is_file = filename != nullptr;
  if (ignored)
    return ;
  field_name = *name;
  field_value.clear();
  if (is_file)
  {
    Params::File upload;
    HeaderValue  type = parse_header_value(headers.get("content-type"));

    upload.name = sanitize_filename(*filename);
    if (upload.name.empty()) // no file chosen
    {
      ignored = true;
      return ;
    }
    upload.key = field_name;
    upload.mimetype = type.value.empty() ? string("application/octet-stream") : boost::algorithm::to_lower_copy(type.value);
    upload.temporary_path = temporary_directory + '/' + Crails::generate_random_string("ABCDEF012345556789", 12);
    file.open(upload.temporary_path, ios::binary | ios::trunc);
    if (!file.is_open())
    {
      logger << Logger::Error << "Cannot open temporary upload file " << upload.temporary_path << Logger::endl;
      ignored = true;
      fail(HttpStatus::internal_server_error);
      return ;
    }
    params->files.push_back(std::move(upload)); // registered right away: Params removes it, even if the upload fails
  }
}

void MultipartParser::part_data(string_view data)
{
  if (ignored)
    return ;
  if (is_file)
  {
    file.write(data.data(), data.size());
    if (!file)
    {
      logger << Logger::Error << "Failed to write an upload to the temporary directory" << Logger::endl;
      ignored = true;
      fail(HttpStatus::internal_server_error);
    }
  }
  else
    field_value.append(data);
}

void MultipartParser::part_end()
{
  if (!ignored)
  {
    if (is_file)
      file.close();
    else
      store_field(*params, field_name, field_value);
  }
  ignored = true;
}

void MultipartParser::parse(string_view chunk)
{
  if (failed() || !scanner)
    return ;
  if (scanner->feed(chunk) == MultipartScanner::Status::Failed && !failed())
    fail(HttpStatus::bad_request);
}

bool MultipartParser::finish()
{
  if (!failed() && scanner && scanner->finish() != MultipartScanner::Status::Finished)
    fail(HttpStatus::bad_request);
  return !failed();
}

MultipartParser::Progress MultipartParser::receive(string_view chunk)
{
  if (failed() || !scanner)
    return Progress::Failed;
  if (total_read >= to_read) // more than announced: not what the client said it would send
  {
    fail(HttpStatus::bad_request);
    return Progress::Failed;
  }
  total_read += chunk.length();
  parse(chunk);
  if (failed())
    return Progress::Failed;
  if (total_read >= to_read)
    return finish() ? Progress::Complete : Progress::Failed;
  return Progress::More;
}

bool MultipartParser::initialize(string_view content_type, uint64_t content_length, Params& target, string directory)
{
  auto boundary = MultipartScanner::boundary_from_content_type(content_type);

  params     = &target;
  to_read    = content_length;
  total_read = 0;
  failure    = HttpStatus::ok;
  ignored    = true;
  scanner.reset();
  temporary_directory = std::move(directory);
  if (!boundary)
    return false;
  MultipartHandler& handler = *this; // converted here, where the private base is accessible
  scanner = make_unique<MultipartScanner>(*boundary, handler);
  return true;
}
