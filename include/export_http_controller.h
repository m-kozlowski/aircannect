#pragma once

#include <memory>

#include "export_task.h"
#include "http_route_module.h"
#include "large_object.h"

class AsyncWebServerRequest;

namespace aircannect {

class ExportCoordinator;
class ReportTask;
class BleSensorSource;
class LargeTextBuffer;

class ExportHttpController final : public HttpRouteModule {
public:
    bool begin(ExportCoordinator &coordinator, ReportTask &reports, BleSensorSource &sensors);
    void register_routes(HttpRouteRegistry &server) override;

    bool build_status_snapshot(LargeTextBuffer &json);

private:
    void send_request(AsyncWebServerRequest *request, ExportEndpoint endpoint,
                      ExportOperation operation) const;
    void send_file_status(AsyncWebServerRequest *request, ExportEndpoint endpoint) const;
    void send_sleephq_sync_status(AsyncWebServerRequest *request) const;

    // Main loop only. Keep the combined SSE snapshot off its stack.
    std::unique_ptr<ExportStatusSnapshot, decltype(&LargeObject::destroy<ExportStatusSnapshot>)>
        snapshot_{nullptr, &LargeObject::destroy<ExportStatusSnapshot>};

    ExportCoordinator *coordinator_ = nullptr;
    ReportTask *reports_ = nullptr;
    BleSensorSource *sensors_ = nullptr;
};

}  // namespace aircannect
