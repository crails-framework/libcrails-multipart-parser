#include <crails/multipart.hpp>
#include <crails/params.hpp>
#include <algorithm>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <unistd.h>

using namespace std;
using namespace Crails;
namespace fs = std::filesystem;
using Progress = MultipartParser::Progress;

static fs::path temp_dir;

static string crlf(const string& text)
{
  string out;
  for (char c : text) { if (c == '\n') out += "\r\n"; else out += c; }
  return out;
}

static string read_file(const string& path)
{
  ifstream file(path, ios::binary);
  stringstream buffer;
  buffer << file.rdbuf();
  return buffer.str();
}

static size_t files_in_temp_dir()
{
  return distance(fs::directory_iterator(temp_dir), fs::directory_iterator());
}

static const string content_type = "multipart/form-data; boundary=XyZ";

// Builds a body the way a browser does
struct Form
{
  string body;

  Form& field(const string& name, const string& value, const string& extra_headers = "")
  {
    body += "--XyZ\r\nContent-Disposition: form-data; name=\"" + name + "\"\r\n" + extra_headers + "\r\n" + value + "\r\n";
    return *this;
  }
  Form& file(const string& name, const string& filename, const string& data, const string& type = "application/octet-stream")
  {
    body += "--XyZ\r\nContent-Disposition: form-data; name=\"" + name + "\"; filename=\"" + filename + "\"\r\n";
    if (!type.empty())
      body += "Content-Type: " + type + "\r\n";
    body += "\r\n" + data + "\r\n";
    return *this;
  }
  string done() const { return body + "--XyZ--\r\n"; }
};

struct Run
{
  Params params;
  MultipartParser parser;
  Progress last = Progress::More;
  size_t completions = 0;
  vector<Progress> sequence;

  // chunk == 0: the body is sent whole
  bool start(const string& type, uint64_t length, const string& dir = temp_dir.string())
  {
    return parser.initialize(type, length, params, dir);
  }
  Progress feed(const string& body, size_t chunk = 0)
  {
    if (chunk == 0) chunk = max<size_t>(body.size(), 1);
    for (size_t i = 0 ; i < body.size() ; i += chunk)
    {
      last = parser.receive(string_view(body).substr(i, chunk));
      sequence.push_back(last);
      if (last == Progress::Complete) ++completions;
      if (last == Progress::Failed) break ;
    }
    return last;
  }
};

static string text(Run& run, const string& key) { return run.params[key].as<string>(); }

int main()
{
  SessionStore::Factory::singleton::initialize();
  temp_dir = fs::temp_directory_path() / ("crails-multipart-test-" + to_string(getpid()));
  fs::remove_all(temp_dir);
  fs::create_directories(temp_dir);

  // Fields, with the CGI naming
  {
    Form form;
    form.field("title", "Hello").field("user[name]", "Ada").field("user[email]", "ada@example.org")
        .field("a[b][c]", "deep").field("tags[]", "one").field("tags[]", "two").field("tags[]", "three")
        .field("title", "Hello again").field("empty", "").field("multi", "line 1\r\nline 2\r\n\r\n--XyZnot a boundary\r\n");
    string body = form.done();
    Run run;
    assert(run.start(content_type, body.size()));
    assert(run.feed(body) == Progress::Complete);
    assert(!run.parser.failed() && run.completions == 1);
    assert(text(run, "title") == "Hello again");                   // the last one wins
    assert(text(run, "user.name") == "Ada" && text(run, "user.email") == "ada@example.org");
    assert(text(run, "a.b.c") == "deep");
    assert(run.params["tags"].is_array());
    assert((run.params["tags"].to_vector<string>() == vector<string>{"one", "two", "three"}));
    assert(run.params["empty"].exists() && text(run, "empty").empty());
    assert(text(run, "multi") == "line 1\r\nline 2\r\n\r\n--XyZnot a boundary\r\n");
    assert(run.params.get_files().empty() && files_in_temp_dir() == 0);
  }

  // Files: streamed to the temporary directory, removed with the params
  {
    string binary;
    for (int i = 0 ; i < 3000 ; ++i) binary += static_cast<char>(i * 7);   // every byte value, and CR LF in the middle
    binary += "\r\n--XyZ-x\r\n--Xy\r\n-\r\n--XyZ q\r\nend";   // near misses of the delimiter, never the delimiter itself
    string body = Form().field("note", "hi").file("avatar", "me.png", binary, "Image/PNG").file("doc", "notes.txt", "", "").done();
    string path;
    {
      Run run;
      assert(run.start(content_type, body.size()));
      assert(run.feed(body) == Progress::Complete);
      assert(text(run, "note") == "hi");
      const Params::File* avatar = run.params.get_upload("avatar");
      assert(avatar && avatar->name == "me.png" && avatar->key == "avatar" && avatar->mimetype == "image/png");
      assert(avatar->temporary_path.compare(0, temp_dir.string().size() + 1, temp_dir.string() + "/") == 0);
      assert(avatar->temporary_path.size() == temp_dir.string().size() + 1 + 12);
      assert(read_file(avatar->temporary_path) == binary);
      const Params::File* doc = run.params.get_upload("doc");
      assert(doc && doc->mimetype == "application/octet-stream" && doc->name == "notes.txt");  // no Content-Type: a default
      assert(read_file(doc->temporary_path).empty());
      assert(run.params.get_files().size() == 2 && files_in_temp_dir() == 2);
      assert(avatar->temporary_path != doc->temporary_path);
      assert(!run.params["avatar"].exists());                       // a file is not a field
      path = avatar->temporary_path;
    }
    assert(!fs::exists(path) && files_in_temp_dir() == 0);          // Params cleans up
  }

  // File names are display names, whatever the browser sent. The real file name is never used on disk.
  {
    for (auto [sent, expected] : vector<pair<string, string>>{
      {"C:\\\\Users\\\\me\\\\report.pdf", "report.pdf"},       // a full path, escaped as a quoted string
      {"C:\\Users\\me\\report.pdf", "C:Usersmereport.pdf"},       // unescaped (old IE): quoted-pairs eat the backslashes, nothing path-like remains
      {"../../etc/passwd", "passwd"},
      {"a+b c.txt", "a+b c.txt"},                                 // '+' is a plus, not a space
      {"caf\xC3\xA9.txt", "caf\xC3\xA9.txt"},
    })
    {
      Run run;
      string body = Form().file("f", sent, "x").done();
      assert(run.start(content_type, body.size()) && run.feed(body) == Progress::Complete);
      assert(run.params.get_files().size() == 1 && run.params.get_files().front().name == expected);
      assert(fs::path(run.params.get_files().front().temporary_path).parent_path() == temp_dir);
    }
    // RFC 2231 / 5987, for browsers and clients that use it
    Run run;
    string body = "--XyZ\r\nContent-Disposition: form-data; name=\"f\"; filename*=UTF-8''r%C3%A9sum%C3%A9%20final.pdf\r\n\r\nx\r\n--XyZ--\r\n";
    assert(run.start(content_type, body.size()) && run.feed(body) == Progress::Complete);
    assert(run.params.get_files().front().name == "r\xC3\xA9sum\xC3\xA9 final.pdf");
    assert(files_in_temp_dir() == 1);
  }
  assert(files_in_temp_dir() == 0);

  // What is not a field, and what is not a file
  {
    Form form;
    form.file("nothing_chosen", "", "", "application/octet-stream");                  // an empty file input
    form.body += "--XyZ\r\nContent-Disposition: form-data\r\n\r\nno name\r\n";
    form.body += "--XyZ\r\nContent-Disposition: form-data; name=\"\"\r\n\r\nempty name\r\n";
    form.body += "--XyZ\r\nContent-Type: text/plain\r\n\r\nno disposition\r\n";
    form.body += "--XyZ\r\nContent-Disposition: attachment; name=\"nope\"\r\n\r\nwrong disposition\r\n";
    form.body += "--XyZ\r\nContent-Disposition: attachment; name=\"nope\"; filename=\"x\"\r\n\r\nwrong disposition\r\n";
    form.field("json", "{\"a\":1}", "Content-Type: application/json\r\n");            // typed, but still a field
    form.body += "--XyZ\r\nCONTENT-disposition: FORM-DATA; NAME=\"shouting\"\r\n\r\nstill works\r\n";
    string body = form.done();
    Run run;
    assert(run.start(content_type, body.size()) && run.feed(body) == Progress::Complete);
    assert(run.params.get_files().empty() && files_in_temp_dir() == 0);
    assert(!run.params["nothing_chosen"].exists() && !run.params["nope"].exists());
    assert(text(run, "json") == "{\"a\":1}" && text(run, "shouting") == "still works");
  }

  // However the network cut the body, the result is the same
  {
    string payload;
    for (int i = 0 ; i < 700 ; ++i) payload += "line " + to_string(i) + "\r\n";
    string body = Form().field("a", "1").field("tags[]", "x").file("f", "f.txt", payload, "text/plain")
                        .field("tags[]", "y").field("z", "last\r").done();
    auto check = [&](Run& run)
    {
      assert(run.completions == 1 && run.last == Progress::Complete && !run.parser.failed());
      assert(text(run, "a") == "1" && text(run, "z") == "last\r");
      assert((run.params["tags"].to_vector<string>() == vector<string>{"x", "y"}));
      assert(run.params.get_files().size() == 1 && read_file(run.params.get_files().front().temporary_path) == payload);
      assert(run.sequence.back() == Progress::Complete);
      for (size_t i = 0 ; i + 1 < run.sequence.size() ; ++i)
        assert(run.sequence[i] == Progress::More);                  // it completes once, on the last byte
    };
    for (size_t chunk : {1, 2, 3, 5, 7, 16, 100, 1000, 4096})
    {
      Run run;
      assert(run.start(content_type, body.size()));
      run.feed(body, chunk);
      check(run);
    }
    for (size_t cut = 1 ; cut < body.size() ; cut += (cut < 400 ? 1 : 97))
    {
      Run run;
      assert(run.start(content_type, body.size()));
      assert(run.parser.receive(string_view(body).substr(0, cut)) == Progress::More);
      assert(run.parser.receive(string_view(body).substr(cut)) == Progress::Complete);
      assert(text(run, "z") == "last\r" && read_file(run.params.get_files().front().temporary_path) == payload);
    }
    assert(files_in_temp_dir() == 0);
  }

  // Real browsers' boundaries and quoting
  {
    string firefox = "-----------------------------41184676334";
    string chrome = "----WebKitFormBoundary7MA4YWxkTrZu0gW";
    for (string boundary : {firefox, chrome})
    {
      string body = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"x\"\r\n\r\nvalue\r\n--" + boundary + "--\r\n";
      for (string type : {"multipart/form-data; boundary=" + boundary, "multipart/form-data; boundary=\"" + boundary + "\"",
                          "Multipart/Form-Data; charset=utf-8; BOUNDARY=" + boundary})
      {
        Run run;
        assert(run.start(type, body.size()) && run.feed(body, 9) == Progress::Complete && text(run, "x") == "value");
      }
    }
    // A boundary made of characters that regular expressions like
    string odd = "a.b+c(d)[e]*f?|g^$";
    string body = "--" + odd + "\r\nContent-Disposition: form-data; name=\"x\"\r\n\r\nv\r\n--" + odd + "--\r\n";
    Run run;
    assert(run.start("multipart/form-data; boundary=\"" + odd + "\"", body.size()) && run.feed(body, 3) == Progress::Complete && text(run, "x") == "v");
  }

  // Unusable requests are refused before reading anything
  {
    Run run;
    assert(!run.start("multipart/form-data", 10));
    assert(!run.start("multipart/form-data; boundary=", 10));
    assert(!run.start("application/x-www-form-urlencoded; boundary=abc", 10));
    assert(!run.start("", 10));
    assert(run.parser.receive("data") == Progress::Failed);         // no scanner: nothing is read
    assert(files_in_temp_dir() == 0);
  }

  // Broken bodies: truncated, no closing delimiter, garbage
  {
    string good = Form().field("a", "1").file("f", "f.bin", string(5000, 'x')).done();
    string without_end = good.substr(0, good.size() - string("--XyZ--\r\n").size());
    for (string broken : {without_end, good.substr(0, good.size() / 2), string("not multipart at all"), string("--XyZ\r\nHeader: unfinished")})
    {
      Run run;
      assert(run.start(content_type, broken.size()));
      assert(run.feed(broken, 11) == Progress::Failed);
      assert(run.parser.failed() && run.parser.failure_status() == HttpStatus::bad_request);
      assert(run.completions == 0);
    }
    assert(files_in_temp_dir() == 0);                               // partial uploads do not stay

    // The client announced more than it sent: still waiting, never completed
    Run waiting;
    assert(waiting.start(content_type, good.size() + 100));
    assert(waiting.feed(good) == Progress::More && !waiting.parser.failed());
  }

  // More than announced, or anything after a failure, is not read
  {
    string good = Form().field("a", "1").done();
    Run run;
    assert(run.start(content_type, good.size()));
    assert(run.parser.receive(good) == Progress::Complete);
    assert(run.parser.receive("more") == Progress::Failed && run.parser.failure_status() == HttpStatus::bad_request);

    Run failed;
    assert(failed.start(content_type, 1000));
    assert(failed.parser.receive("garbage, ") == Progress::More);
    assert(failed.parser.receive(string(1000, 'x')) == Progress::Failed);
    auto status = failed.parser.failure_status();
    assert(failed.parser.receive("--XyZ--\r\n") == Progress::Failed && failed.parser.failure_status() == status);
  }

  // Limits of the scanner: too many parts, huge part headers
  {
    string many;
    for (int i = 0 ; i < 1100 ; ++i) many += "--XyZ\r\nContent-Disposition: form-data; name=\"f" + to_string(i) + "\"\r\n\r\nv\r\n";
    many += "--XyZ--\r\n";
    Run run;
    assert(run.start(content_type, many.size()) && run.feed(many, 4000) == Progress::Failed);
    assert(run.parser.failure_status() == HttpStatus::bad_request);
    string big_header = "--XyZ\r\nContent-Disposition: form-data; name=\"a\"\r\nX-Padding: " + string(100000, 'p') + "\r\n\r\nv\r\n--XyZ--\r\n";
    Run big;
    assert(big.start(content_type, big_header.size()) && big.feed(big_header, 1000) == Progress::Failed);
  }

  // The temporary directory cannot be written: the upload is refused, not silently lost
  {
    string body = Form().field("a", "1").file("f", "f.bin", "data").field("b", "2").done();
    Run run;
    assert(run.start(content_type, body.size(), (temp_dir / "does-not-exist").string()));
    assert(run.feed(body) == Progress::Failed);
    assert(run.parser.failure_status() == HttpStatus::internal_server_error);
    assert(run.params.get_files().empty());
    assert(run.completions == 0);
  }

  // Hostile field names never throw, and never reach outside of the params
  {
    vector<string> names = {"[", "]", "[]", "][", "a[", "a]", "a[]", "a[][]", ".", "..", "a.", ".a", "a..b", "[[a]]", "a[b", "x[]y",
                            string(5000, 'n'), string(300, '[') + string(300, ']'), "\xC3\xA9[\xC3\xA8]", " ", "a b", "__proto__", "a.b[c]"};
    Run run;
    Form form;
    for (const string& name : names) form.field(name, "v");
    string body = form.done();
    assert(run.start(content_type, body.size()));
    Progress result = Progress::More;
    try { result = run.feed(body, 50); }
    catch (const exception& error) { cerr << "field name made the parser throw: " << error.what() << endl; assert(false); }
    assert(result == Progress::Complete);
    assert(run.params.get_files().empty());
    assert(text(run, "a.b.c") == "v");                              // "a.b[c]" is valid; the names with empty segments were skipped, not thrown
  }

  // A big upload, in network sized chunks
  {
    mt19937 rng(7);
    string data(6 * 1024 * 1024, '\0');
    for (char& c : data) c = static_cast<char>(rng());
    string body = Form().field("a", "1").file("big", "big.bin", data).done();
    Run run;
    assert(run.start(content_type, body.size()));
    assert(run.feed(body, 16 * 1024) == Progress::Complete);
    assert(read_file(run.params.get_files().front().temporary_path) == data);
  }

  // The parser can be reused for another request
  {
    MultipartParser parser;
    Params first, second;
    string one = Form().field("a", "1").done(), two = Form().field("b", "2").done();
    assert(parser.initialize(content_type, one.size(), first, temp_dir.string()) && parser.receive(one) == Progress::Complete);
    assert(parser.initialize(content_type, two.size(), second, temp_dir.string()) && parser.receive(two) == Progress::Complete);
    assert(first["a"].as<string>() == "1" && !first["b"].exists());
    assert(second["b"].as<string>() == "2" && !second["a"].exists());
  }

  assert(files_in_temp_dir() == 0);
  fs::remove_all(temp_dir);
  cout << "ok" << endl;
  return 0;
}
