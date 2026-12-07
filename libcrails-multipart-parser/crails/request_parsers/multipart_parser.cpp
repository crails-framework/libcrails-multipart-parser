#include <crails/server/connection.hpp>
#include <crails/context.hpp>
#include <crails/logger.hpp>
#include <crails/server.hpp>
#include <boost/lexical_cast.hpp>
#include "multipart_parser.hpp"

using namespace std;
using namespace Crails;

void RequestMultipartParser::operator()(Context& context, function<void(RequestParser::Status)> callback) const
{
  static const regex is_multipart("^multipart/form-data", regex_constants::extended | regex_constants::icase);
  const HttpRequest& request = context.connection->get_request();

  if (request.method() != HttpVerb::get && content_type_matches(request, is_multipart))
  {
    parse_multipart(context, [callback]()
    {
      callback(RequestParser::Stop);
    });
  }
  else
    callback(RequestParser::Continue);
}

RequestMultipartParser::PendingBody::PendingBody(Context& c)
  :
  connection(*c.connection),
  params(c.params)
{
}

void RequestMultipartParser::reject(shared_ptr<PendingBody> pending_body, Context& context, HttpStatus status) const
{
  auto callback = std::move(pending_body->finished_callback);

  pending_body->finished_callback = function<void()>();
  context.response.set_status_code(status);
  context.response.send();
  if (callback)
    callback();
}

void RequestMultipartParser::on_receive(shared_ptr<PendingBody> pending_body, Context& context, std::string_view chunk) const
{
  if (!pending_body->finished_callback) // already answered: the rest of the body is ignored
    return ;
  switch (pending_body->multipart_parser.receive(chunk))
  {
  case MultipartParser::Progress::More:
    break ;
  case MultipartParser::Progress::Failed:
    reject(pending_body, context, pending_body->multipart_parser.failure_status());
    break ;
  case MultipartParser::Progress::Complete:
    {
      auto callback = std::move(pending_body->finished_callback);

      pending_body->finished_callback = function<void()>();
      callback();
    }
    break ;
  }
}

static string get_content_type(const HttpRequest& request)
{
  auto field = request.find(HttpHeader::content_type);

  if (field != request.end())
    return string(field->value().data(), field->value().length());
  return string();
}

static uint64_t get_content_length(const HttpRequest& request)
{
  auto field = request.find(HttpHeader::content_length);

  if (field != request.end())
  {
    try { return boost::lexical_cast<uint64_t>(field->value()); }
    catch (const boost::bad_lexical_cast&) {}
  }
  return 0;
}

void RequestMultipartParser::parse_multipart(Context& context, function<void()> finished_callback) const
{
  shared_ptr<PendingBody> pending_body = make_shared<PendingBody>(context);
  auto connection = context.connection;

  pending_body->finished_callback = finished_callback;
  const HttpRequest& request = context.connection->get_request();
  uint64_t content_length = get_content_length(request);

  if (!pending_body->multipart_parser.initialize(get_content_type(request), content_length, context.params, Server::get_temporary_path()))
    reject(pending_body, context, HttpStatus::bad_request);       // no boundary
  else if (content_length == 0)
    reject(pending_body, context, HttpStatus::length_required);   // would wait forever for a body
  else
  {
    connection->on_received_body_chunk([this, &context, pending_body](string_view chunk)
    {
      on_receive(pending_body, context, chunk);
    });
  }
}
