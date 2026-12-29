/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * otlp_http.h - Worker-local OTLP/HTTP transport.
 */

#ifndef XPP_TRACING_OTLP_HTTP_H
#define XPP_TRACING_OTLP_HTTP_H

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/c_string.h>
#include <xpp/http/method.h>
#include <xpp/http/status.h>
#include <xpp/io/error.h>
#include <xpp/serde/protobuf.h>
#include <xpp/span.h>
#include <xpp/tracing/field.h>
#include <xpp/tracing/otlp_proto.h>
#include <xpp/vec.h>

#include <x/base/error.h>
#include <x/base/event.h>
#include <x/base/hex.h>
#include <x/base/random.h>
#include <x/base/time.h>
#include <x/http/client.h>
#include <x/http/client_pool.h>

namespace xpp {
namespace tracing {
namespace _ {

// RFC 3986 path and query characters. Validate escapes without decoding the request target.
inline bool otlp_valid_target(Text target) noexcept {
  for (size_t i = 0; i < target.size(); ++i) {
    const char c = target.data()[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
        (c && std::strchr("-._~!$&'()*+,;=:@/?", c)))
      continue;
    uint8_t byte;
    size_t  size = 1;
    if (c != '%' || target.size() - i < 3 || xHexDecode(target.data() + i + 1, 2, &byte, &size))
      return false;
    i += 2;
  }
  return true;
}

inline io::Result<CString> otlp_endpoint(Text endpoint) {
  const char   path[] = "/v1/traces";
  const char  *data   = endpoint.data();
  const size_t size   = endpoint.size();
  if (size < 7 || size > SIZE_MAX - sizeof(path))
    return err(io::Error(io::ErrorKind::InvalidInput));
  const bool secure = size >= 8 && http::_::eq_ci_ascii(data, 8, "https://");
  if (!secure && !http::_::eq_ci_ascii(data, 7, "http://"))
    return err(io::Error(io::ErrorKind::InvalidInput));

  size_t origin = secure ? 8 : 7;
  while (origin < size && data[origin] != '/' && data[origin] != '?')
    ++origin;
  if (std::memchr(data, '\0', origin) || !otlp_valid_target(Text(data + origin, size - origin)))
    return err(io::Error(io::ErrorKind::InvalidInput));

  // Lend the client a terminated origin to check the host, IP literal and port, then
  // reuse that buffer to append the requested path and query.
  Vec<char> result;
  if (result.try_reserve(size + sizeof(path)).is_err())
    return err(io::Error(io::ErrorKind::OutOfMemory));
  result.extend_from_slice({data, origin});
  result.push('\0');
  if (!xHttpClientValidOrigin(result.data())) return err(io::Error(io::ErrorKind::InvalidInput));
#if !defined(X_HAS_OPENSSL) && !defined(X_HAS_MBEDTLS)
  if (secure) return err(io::Error::from_xerrno(xErrno_NotSupported));
#endif

  // A bare origin or trailing slash uses the signal's default route. Retain its query.
  result.pop();
  size_t suffix = origin;
  if (suffix < size && data[suffix] == '/') ++suffix;
  if (suffix == size || data[suffix] == '?')
    result.extend_from_slice({path, sizeof(path) - 1});
  else
    suffix = origin;
  result.extend_from_slice({data + suffix, size - suffix});
  result.push('\0');
  return ok(CString(result.data()));
}

// Borrow one response field only during the C response callback.
template <size_t N> inline Text otlp_header(const xHttpCtx &ctx, const char (&prefix)[N]) noexcept {
  if (!ctx.headers) return {};
  const char *line = ctx.headers;
  const char *end  = line + ctx.headers_len;
  while (line < end) {
    const auto *lf = static_cast<const char *>(std::memchr(line, '\n', end - line));
    if (!lf) break;
    constexpr size_t length = N - 1;
    if (static_cast<size_t>(lf - line) >= length && http::_::eq_ci_ascii(line, length, prefix)) {
      const char *p = line + length;
      while (p < lf && (*p == ' ' || *p == '\t'))
        ++p;
      const char *last = lf;
      while (last > p && (last[-1] == '\r' || last[-1] == ' ' || last[-1] == '\t'))
        --last;
      return Text(p, static_cast<size_t>(last - p));
    }
    line = lf + 1;
  }
  return {};
}

// Retry-After is either delta seconds or a UTC HTTP date. A delay beyond the remaining
// budget suppresses the retry. Unrecognized values fall back to exponential backoff.
inline uint64_t otlp_retry_delay(Text value) noexcept {
  if (value.empty()) return 0;
  if (value.data()[0] >= '0' && value.data()[0] <= '9') {
    uint64_t seconds = 0;
    for (size_t i = 0; i < value.size(); ++i) {
      const char c = value.data()[i];
      if (c < '0' || c > '9') return 0;
      seconds = seconds * 10 + static_cast<unsigned>(c - '0');
      if (seconds > UINT32_MAX) return UINT64_MAX;
    }
    return seconds * 1000;
  }
  // IMF-fixdate, e.g. Wed, 21 Oct 2015 07:28:00 GMT.
  if (value.size() != 29 || Text(value.data() + 25, 4) != " GMT") return 0;
  char date[30] = {};
  std::memcpy(date, value.data(), value.size());
  std::tm tm       = {};
  char    month[4] = {};
  if (std::sscanf(date, "%*3s, %2d %3s %4d %2d:%2d:%2d", &tm.tm_mday, month, &tm.tm_year,
                  &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6)
    return 0;
  const char  months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
  const char *found    = std::strstr(months, month);
  if (!found || (found - months) % 3 != 0 || tm.tm_year < 1970 || tm.tm_year > 3000) return 0;
  tm.tm_mon = static_cast<int>((found - months) / 3);
  tm.tm_year -= 1900;
#ifdef _WIN32
  const auto seconds = _mkgmtime(&tm);
#else
  const auto seconds = timegm(&tm);
#endif
  if (seconds <= 0) return 0;
  const uint64_t when = static_cast<uint64_t>(seconds) * 1000;
  const uint64_t now  = xWallMs();
  return when > now ? when - now : 0;
}

struct OtlpReply {
  static int response(xHttpCtx *ctx, void *arg) noexcept {
    auto &reply  = *static_cast<OtlpReply *>(arg);
    reply.status = ctx->status_code;
    // With no body bytes, on_response runs at completion. A failed transfer clears
    // status_code but keeps the final header block, including its HTTP/1.1 or HTTP/2 line.
    if (!reply.status && ctx->headers && ctx->headers_len) {
      const auto *space =
        static_cast<const char *>(std::memchr(ctx->headers, ' ', ctx->headers_len));
      if (space)
        reply.status =
          http::_::parse_leading_digits(space + 1, ctx->headers + ctx->headers_len - space - 1);
    }
    if (reply.status == 429 || reply.status == 503)
      reply.retry_ms = otlp_retry_delay(otlp_header(*ctx, "retry-after:"));
    if (reply.status == 200) {
      const auto type = otlp_header(*ctx, "content-type:");
      size_t     len  = 0;
      while (len < type.size() && type.data()[len] != ';')
        ++len;
      while (len && (type.data()[len - 1] == ' ' || type.data()[len - 1] == '\t'))
        --len;
      reply.protobuf = http::_::eq_ci_ascii(type.data(), len, "application/x-protobuf");
    }
    return 0;
  }

  static int receive(const char *data, size_t size, void *arg) noexcept {
    auto &reply = *static_cast<OtlpReply *>(arg);
    if (size > 4 * 1024 * 1024 - reply.received) {
      reply.error = xHttpClientError_Write;
      return -1;
    }
    reply.received += size;
    // Apply the same limit to discarded bodies. Only a protobuf 200 needs decoding.
    if (!reply.protobuf) return 0;
    if (reply.body.try_extend_from_slice({reinterpret_cast<const uint8_t *>(data), size})
          .is_err()) {
      reply.error = xHttpClientError_NoMemory;
      return -1;
    }
    return 0;
  }

  static void complete(xHttpCtx *ctx, void *arg) noexcept {
    auto &reply = *static_cast<OtlpReply *>(arg);
    if (!reply.error) reply.error = ctx->curl_code;
    reply.done = true;
  }

  bool retryable() const noexcept {
    const bool transient = error == xHttpClientError_Connect || error == xHttpClientError_Dns ||
                           error == xHttpClientError_Send || error == xHttpClientError_Receive ||
                           error == xHttpClientError_Empty || error == xHttpClientError_Truncated;
    if (!status) return transient;
    return (!error || transient) &&
           (status == 408 || status == 429 || status == 502 || status == 503 || status == 504);
  }

  io::Result<void> result(size_t &rejected) {
    if (error == xHttpClientError_Timeout) return err(io::Error(io::ErrorKind::TimedOut));
    if (error == xHttpClientError_Connect) return err(io::Error(io::ErrorKind::ConnectionRefused));
    if (error == xHttpClientError_Dns) return err(io::Error(io::ErrorKind::HostNotFound));
    if (error == xHttpClientError_NoMemory) return err(io::Error(io::ErrorKind::OutOfMemory));
    if (error == xHttpClientError_Write) return err(io::Error(io::ErrorKind::LimitExceeded));
    if (error || status != 200) return err(io::Error(io::ErrorKind::Other));
    if (!protobuf) return err(io::Error(io::ErrorKind::InvalidData));
    if (body.empty()) return ok;
    auto response = serde::protobuf::decode<OtlpResponse>(Bytes::from(std::move(body)));
    if (!response) return err(io::Error(io::ErrorKind::InvalidData));
    const int64_t count = response->partial.rejected_spans;
    if (!count) return ok; // A message with zero rejections is only a warning.
    if (count < 0 || static_cast<uint64_t>(count) > rejected)
      return err(io::Error(io::ErrorKind::InvalidData));
    rejected = static_cast<size_t>(count);
    return err(io::Error(io::ErrorKind::Other));
  }

  Vec<uint8_t> body;
  size_t       received = 0;
  int          error    = 0;
  long         status   = 0;
  uint64_t     retry_ms = 0;
  bool         protobuf = false;
  bool         done     = false;
};

// This client and all callbacks run on the dedicated worker. The C API borrows the payload
// until on_done. A rejected submission transfers nothing and will never call on_done.
class OtlpHttp {
public:
  explicit OtlpHttp(long timeout_ms) {
    xHttpClientConf conf    = {};
    conf.proxy              = "";
    conf.connect_timeout_ms = timeout_ms;
    conf.max_connections    = 1;
    conf.max_requests       = 1;
    conf.user_agent         = "OTel-OTLP-Exporter-xpp";
    m_client                = xHttpClientCreate(&conf);
  }
  ~OtlpHttp() {
    xHttpClientDestroy(m_client);
  }
  OtlpHttp(const OtlpHttp &)            = delete;
  OtlpHttp &operator=(const OtlpHttp &) = delete;

  io::Result<void> post(const CString &endpoint, const Vec<uint8_t> &body, long timeout_ms,
                        size_t &rejected) {
    if (!m_client) return err(io::Error(io::ErrorKind::OutOfMemory));
    const char      *headers[] = {"Content-Type: application/x-protobuf",
                                  "Accept: application/x-protobuf", nullptr};
    xHttpRequestConf request   = {};
    request.url                = endpoint.c_str();
    request.method             = xHttpMethod_POST;
    request.headers            = headers;
    request.on_response        = &OtlpReply::response;
    request.on_data            = &OtlpReply::receive;
    request.on_done            = &OtlpReply::complete;
    const auto     loop        = xEventLoopCurrent();
    const uint64_t deadline    = xMonoMs() + timeout_ms;
    for (unsigned attempt = 0;; ++attempt) {
      const uint64_t start = xMonoMs();
      if (start >= deadline) return err(io::Error(io::ErrorKind::TimedOut));
      request.timeout_ms = static_cast<long>(deadline - start);
      OtlpReply  reply;
      const auto rc = xHttpClientDoBytes(m_client, &request, body.data(), body.len(), &reply);
      if (rc != xErrno_Ok) return err(io::Error::from_xerrno(rc));
      while (!reply.done)
        xEventLoopRun(loop, X_RUN_WAIT);
      if (!reply.retryable() || attempt == 2) return reply.result(rejected);

      // Bounded exponential backoff with jitter, sharing one deadline across all attempts.
      const unsigned base   = 100u << attempt;
      uint32_t       jitter = 0;
      if (xRandomBytes(&jitter, sizeof(jitter)) != xErrno_Ok) jitter = static_cast<uint32_t>(start);
      const uint64_t delay = reply.retry_ms ? reply.retry_ms : base + jitter % base;
      const uint64_t now   = xMonoMs();
      if (now >= deadline || delay >= deadline - now) return reply.result(rejected);
      bool elapsed = false;
      if (!xTimerStart([](void *arg) { *static_cast<bool *>(arg) = true; }, &elapsed, nullptr,
                       delay, 0))
        return err(io::Error(io::ErrorKind::OutOfMemory));
      while (!elapsed)
        xEventLoopRun(loop, X_RUN_WAIT);
    }
  }

private:
  xHttpClient m_client;
};

} // namespace _
} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_OTLP_HTTP_H
