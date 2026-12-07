# libcrails-multipart-parser

Request parser for Crails, reading `multipart/form-data` bodies (HTML forms and file uploads).

* regular fields end up in the request params 
* a part with a `filename` is streamed to a temporary file and listed in `params.get_files()`

The framing of the body (boundaries, part headers, chunks cut anywhere) is done by `MultipartScanner` from libcrails-mime.
