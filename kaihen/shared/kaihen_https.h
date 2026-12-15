#pragma once

// A small HTTPS GET for KaiKart's install steps (kaikart_install.cpp): one request per object, an
// optional byte range, redirects followed, the body read in pieces. mbed TLS checks the server
// against a certificate bundle (SetCaBundle, before the first request).
#include <cstdint>
#include <memory>
#include <string>

namespace kaihen_https {

// The PEM certificate bundle servers are checked against, e.g. "sdmc:/wiicompiled/cacert.pem".
void SetCaBundle(const std::string& path);

class Get {
public:
    Get();
    ~Get();
    Get(const Get&) = delete;
    Get& operator=(const Get&) = delete;

    // Requests `url` (https only), from byte `from` to byte `to` inclusive (to == UINT64_MAX: to the
    // end). False with `error` set when it fails or the server answers with anything but the data.
    // Failures that may pass by themselves (connection, 5xx, a 200 to a range) are tried again
    // quietly, up to four times in about 7 s.
    bool Open(const std::string& url, uint64_t from, uint64_t to, std::string& error);
    // Reads up to `size` bytes of the body: the count, 0 at its end, or -1 with `error` set.
    int64_t Read(void* buffer, size_t size, std::string& error);
    // The body's length (the range's, for a range), or UINT64_MAX when the server didn't say.
    uint64_t Length() const;
    // For a range: the whole object's size (Content-Range), or UINT64_MAX when the server didn't say.
    uint64_t Total() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace kaihen_https
