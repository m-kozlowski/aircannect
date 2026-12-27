#pragma once

#include "export_http_client.h"
#include "large_json_allocator.h"

namespace aircannect {

struct ExportJsonReply {
    ExportHttpResponse response;
    LargeJsonAllocator allocator;
    JsonDocument document{&allocator};

    bool parse(ExportHttpClient &http, int expected, const char *error) {
        if (response.status == expected &&
            !deserializeJson(document, response.body.c_str(), response.body.length())) {
            return true;
        }

        http.set_error(allocator.allocation_failed() ? "response_alloc_failed" : error);
        return false;
    }
};

}  // namespace aircannect
