#include "async_prepared_response.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "memory_manager.h"
#include "async_tcp_dispatch.h"
#include "hex_util.h"

namespace aircannect {
namespace {

static constexpr size_t PREPARED_RESPONSE_BUFFER_BYTES = 4096;
constexpr size_t ChunkPrefix = 6; // Up to four hex digits, then CRLF.
static_assert(PREPARED_RESPONSE_BUFFER_BYTES <= 0xffff);

}  // namespace

struct AsyncPreparedResponse::Wake : PreparedReadSignal, std::enable_shared_from_this<Wake> {
    struct Message { std::shared_ptr<Wake> wake; uint32_t generation; };
    AsyncPreparedResponse *owner = nullptr;
    AsyncWebServerRequest *request = nullptr;
    uint32_t generation = 0;
    std::atomic<uint32_t> waiting{0};

    void notify(uint32_t ticket) override {
        if (waiting.load() != ticket) return;
        auto *message = new (std::nothrow) Message{shared_from_this(), ticket};
        if (message && !ac_async_tcp_dispatch(resume, message)) delete message;
    }

    static void resume(void *context) {
        std::unique_ptr<Message> message(static_cast<Message *>(context));
        Wake &state = *message->wake;
        if (!state.owner || state.waiting != message->generation) return;
        state.owner->pump(state.request);
    }
};

AsyncPreparedResponse::AsyncPreparedResponse(
    int status_code,
    const char *content_type,
    size_t content_length,
    AwsResponseFiller content)
    : AsyncPreparedResponse(content_type, content_length, StreamFiller{}) {
    _code = status_code;
    content_ = std::move(content);
}

AsyncPreparedResponse::AsyncPreparedResponse(
    const char *content_type, std::optional<size_t> length, StreamFiller stream)
    : stream_(std::move(stream)) {
    _code = 200;
    _contentType = content_type ? content_type : "";
    _contentLength = length.value_or(0);
    _sendContentLength = length.has_value();
    _chunked = !length;
    source_ended_ = length == 0;
    addHeader("Connection", "close", false);

    if (!source_ended_) {
        buffer_capacity_ = PREPARED_RESPONSE_BUFFER_BYTES;
        buffer_ = static_cast<uint8_t *>(
            Memory::alloc_large(buffer_capacity_, false));
    }
}

AsyncPreparedResponse::AsyncPreparedResponse(
    const char *content_type,
    size_t content_length,
    AwsResponseFiller content)
    : AsyncPreparedResponse(
          200, content_type, content_length, std::move(content)) {}

AsyncPreparedResponse::~AsyncPreparedResponse() {
    if (wake_) {
        wake_->waiting = 0;
        wake_->owner = nullptr;
        wake_->request = nullptr;
    }
    if (buffer_) Memory::free(buffer_);
}

bool AsyncPreparedResponse::_sourceValid() const {
    return (!_chunked && _contentLength == 0) ||
        ((content_ || stream_) && buffer_ && buffer_capacity_ > 0);
}

void AsyncPreparedResponse::_respond(AsyncWebServerRequest *request) {
    if (!request || !_sourceValid()) {
        if (request) fail(request);
        return;
    }

    if (!source_ended_ && !fill_pending(request)) {
        fail(request);
        return;
    }

    _assembleHead(assembled_headers_, request->version());
    _state = RESPONSE_HEADERS;
    (void)_ack(request, 0, 0);
}

bool AsyncPreparedResponse::fill_pending(AsyncWebServerRequest *request) {
    if (buffer_length_ > buffer_offset_) return true;
    if (source_ended_) return true;

    const size_t requested = _chunked ? buffer_capacity_ - ChunkPrefix - 2
                                       : std::min(buffer_capacity_, _contentLength - _sentLength);
    size_t filled;
    if (stream_) {
        const auto read = stream_(buffer_ + (_chunked ? ChunkPrefix : 0), requested, _sentLength);
        if (_chunked && read.state == PreparedByteReadState::End) {
            memcpy(buffer_, "0\r\n\r\n", 5);
            buffer_offset_ = 0;
            buffer_length_ = 5;
            source_ended_ = true;
            return true;
        }
        if (read.state == PreparedByteReadState::Retry && read.wait && _sentLength) {
            if (!wake_) {
                try { wake_ = std::make_shared<Wake>(); }
                catch (const std::bad_alloc &) { return false; } // ACK/poll fallback.
                wake_->owner = this;
                wake_->request = request;
            }

            if (!++wake_->generation) ++wake_->generation;
            wake_->waiting = wake_->generation;
            read.wait->arm(wake_, wake_->waiting);
        }
        filled = read.state == PreparedByteReadState::Retry ? RESPONSE_TRY_AGAIN :
                 read.state == PreparedByteReadState::Data ? read.bytes : 0;
    } else {
        filled = content_(buffer_, requested, _sentLength);
    }
    if (filled == RESPONSE_TRY_AGAIN) {
        if (_sentLength == 0) source_ended_ = true;
        return false;
    }
    if (filled == 0 || filled > requested) {
        source_ended_ = true;
        return false;
    }

    buffer_offset_ = 0;
    buffer_length_ = filled;
    _sentLength += filled;
    if (_chunked) {
        // Only payload advances the producer offset. TCP accounts for framing too.
        buffer_offset_ = ChunkPrefix - 2;
        for (size_t n = filled; n; n >>= 4) {
            buffer_[--buffer_offset_] = hex_digit(n & 15, HexCase::Lower);
        }
        memcpy(buffer_ + ChunkPrefix - 2, "\r\n", 2);
        memcpy(buffer_ + ChunkPrefix + filled, "\r\n", 2);
        buffer_length_ += ChunkPrefix + 2;
    } else {
        source_ended_ = _sentLength == _contentLength;
    }
    return true;
}

void AsyncPreparedResponse::fail(AsyncWebServerRequest *request) {
    _state = RESPONSE_FAILED;
    // close() destroys the request inline, before its ACK callback returns.
    if (request && request->client()) request->client()->abort();
}

size_t AsyncPreparedResponse::_ack(AsyncWebServerRequest *request,
                                   size_t len,
                                   uint32_t time) {
    (void)time;
    _ackedLength += len;
    if (_state == RESPONSE_WAIT_ACK) {
        if (_ackedLength >= _writtenLength) _state = RESPONSE_END;
        return 0;
    }

    return pump(request);
}

size_t AsyncPreparedResponse::pump(AsyncWebServerRequest *request) {
    if (wake_) wake_->waiting = 0;
    if (!request || !request->client() || !_sourceValid()) {
        if (request) fail(request);
        return 0;
    }

    size_t queued = 0;

    if (_state == RESPONSE_HEADERS) {
        const size_t remaining =
            assembled_headers_.length() - written_headers_length_;
        const size_t added = request->client()->add(
            assembled_headers_.c_str() + written_headers_length_, remaining);
        written_headers_length_ += added;
        _writtenLength += added;
        queued += added;

        if (written_headers_length_ < assembled_headers_.length()) {
            if (queued > 0 && !request->client()->send()) fail(request);
            return queued;
        }

        assembled_headers_ = String();
        _state = RESPONSE_CONTENT;
    }

    while (_state == RESPONSE_CONTENT && request->client()->space() > 0) {
        if (buffer_offset_ >= buffer_length_) {
            buffer_offset_ = 0;
            buffer_length_ = 0;

            if (source_ended_) break;
            if (!fill_pending(request)) {
                if (source_ended_) {
                    fail(request);
                    return 0;
                }
                break;
            }
        }

        const size_t pending = buffer_length_ - buffer_offset_;
        const size_t added = request->client()->add(
            reinterpret_cast<const char *>(buffer_ + buffer_offset_), pending);
        if (added == 0) break;

        buffer_offset_ += added;
        _writtenLength += added;
        queued += added;
    }

    if (_state == RESPONSE_CONTENT && source_ended_ &&
        buffer_offset_ >= buffer_length_) {
        _state = RESPONSE_WAIT_ACK;
    }

    if (queued > 0 && !request->client()->send()) fail(request);
    return queued;
}

}  // namespace aircannect
