#include "storage_remote_client.h"

#include <Arduino.h>
#include <lwip/dns.h>
#include <lwip/ip_addr.h>
#include <lwip/tcpip.h>

#include "debug_log.h"
#include "string_util.h"

namespace aircannect {
namespace {

class LwipCoreGuard {
public:
#ifdef CONFIG_LWIP_TCPIP_CORE_LOCKING
    LwipCoreGuard()
        : locked_(!sys_thread_tcpip(LWIP_CORE_LOCK_QUERY_HOLDER)) {
        if (locked_) LOCK_TCPIP_CORE();
    }

    ~LwipCoreGuard() {
        if (locked_) UNLOCK_TCPIP_CORE();
    }

private:
    bool locked_ = false;
#else
    LwipCoreGuard() = default;
#endif
};

}  // namespace

void StorageRemoteHost::reset() {
    if (state_.load() != State::Pending) state_.store(State::Idle);
}

void StorageRemoteHost::complete(const void *address, int error) {
    const auto *ip = static_cast<const ip_addr_t *>(address);
    if (!ip || !ipaddr_ntoa_r(ip, address_, sizeof(address_))) {
        error_ = error ? error : ERR_VAL;
        state_.store(State::Error);
        return;
    }
    state_.store(State::Ready);
}

StorageRemoteResult StorageRemoteHost::step(const char *tag, const char *host,
                                             char *error, size_t size) {
    const State state = state_.load();
    if (state == State::Pending) {
        if (millis() - started_ms_ < AC_STORAGE_REMOTE_TIMEOUT_MS) {
            return StorageRemoteResult::Waiting;
        }

        // The outstanding callback still owns the resolver until it returns.
        copy_cstr(error, size, "dns_timeout");
        return StorageRemoteResult::Error;
    }

    if (state == State::Idle || strcmp(host_, host) != 0) {
        copy_cstr(host_, sizeof(host_), host);
        started_ms_ = millis();
        state_.store(State::Pending);
        Log::logf(CAT_EXPORT, LOG_INFO, "[%s] resolving host=%s\n", tag, host);

        auto callback = [](const char *, const ip_addr_t *ip, void *arg) {
            static_cast<StorageRemoteHost *>(arg)->complete(ip, ip ? ERR_OK : ERR_TIMEOUT);
        };

        ip_addr_t address = {};
        err_t rc;
        {
            LwipCoreGuard guard;
            rc = dns_gethostbyname_addrtype(host, &address, callback, this,
                                            LWIP_DNS_ADDRTYPE_IPV4_IPV6);
        }

        if (rc == ERR_INPROGRESS) return StorageRemoteResult::Waiting;
        complete(rc == ERR_OK ? &address : nullptr, rc);
    }

    if (state_.load() == State::Error) {
        if (error && size) snprintf(error, size, "dns_lookup_failed:%d", error_);
        return StorageRemoteResult::Error;
    }

    Log::logf(CAT_EXPORT, LOG_INFO, "[%s] resolved host=%s address=%s ms=%lu\n",
              tag, host, address_, static_cast<unsigned long>(millis() - started_ms_));
    return StorageRemoteResult::Ready;
}

bool storage_remote_path(const char *base, const char *absolute, char *out, size_t size) {
    if (!absolute || absolute[0] != '/' || !out || !size) return false;
    const char *relative = absolute + 1;
    const int n = snprintf(out, size, "%s%s%s", base, *base && *relative ? "/" : "", relative);
    return n >= 0 && static_cast<size_t>(n) < size;
}

}  // namespace aircannect
