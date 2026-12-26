#pragma once

#include <stddef.h>
#include <stdint.h>
#include <memory>

#include <Arduino.h>

#include "app_config.h"
#include "app_config_registry.h"

namespace aircannect {

enum class ConfigFieldDisposition : uint8_t {
    Accepted,
    UnknownKey,
    NotProvisionable,
    InvalidValue,
    TransactionInactive,
};

struct ConfigFieldUpdate {
    ConfigFieldDisposition disposition =
        ConfigFieldDisposition::TransactionInactive;
    bool changed = false;
    uint32_t dirty = 0;

    bool accepted() const {
        return disposition == ConfigFieldDisposition::Accepted;
    }
};

struct ConfigTransactionResult {
    size_t accepted_fields = 0;
    size_t changed_fields = 0;
    uint32_t dirty = 0;
    uint32_t revision = 0;
    bool persisted = false;
    AppConfigGroup rejected_group = AppConfigGroup::Count;
    const char *error = nullptr;
};

class ConfigService {
public:
    class PreparedUpdate {
    public:
        bool valid() const { return store_ != nullptr; }
        const AppConfigData &data() const { return store_->data(); }
        const ConfigTransactionResult &result() const { return result_; }

    private:
        friend class ConfigService;
        std::unique_ptr<AppConfig> store_;
        ConfigTransactionResult result_;
    };

    using ApplyRuntimeEffects = void (*)(void *context,
                                         const AppConfigData &config,
                                         uint32_t dirty);

    // Lifecycle and immutable view
    ConfigService() = default;
    ~ConfigService();
    ConfigService(const ConfigService &) = delete;
    ConfigService &operator=(const ConfigService &) = delete;

    bool begin();
    const AppConfigData &data() const { return store_.data(); }
    bool onboarding_complete() const {
        return store_.data().onboarding_complete;
    }
    uint32_t revision() const { return revision_; }

    // Runtime publication
    void set_runtime_effects(ApplyRuntimeEffects apply, void *context);
    void activate_runtime_effects(bool apply_current = true);

    // Strict transactions
    bool begin_transaction();
    ConfigFieldUpdate set_transaction_value(const char *key,
                                             const String &value,
                                             bool preserve_secret_sentinel,
                                             bool provisionable_only = false);
    ConfigFieldUpdate set_transaction_keybindings(
        const ButtonBindingConfig &keybindings);
    ConfigTransactionResult commit_transaction();
    PreparedUpdate prepare_transaction();
    ConfigTransactionResult commit_prepared(PreparedUpdate update);
    void cancel_transaction() { clear_transaction(); }

    ConfigFieldUpdate set_value(const char *key,
                                const String &value,
                                bool preserve_secret_sentinel,
                                ConfigTransactionResult *transaction = nullptr);
    ConfigFieldUpdate set_keybindings(
        const ButtonBindingConfig &keybindings,
        ConfigTransactionResult *transaction = nullptr);
    bool replace_as11_ble_credentials(const char *address,
                                      const char *client_id,
                                      const char *master_key_hex);
    bool complete_onboarding(const char *http_user = nullptr,
                             const char *http_password = nullptr);
    ConfigTransactionResult reset();

private:
    void clear_transaction();
    void publish_changes(uint32_t dirty);

    AppConfig store_;

    ApplyRuntimeEffects apply_runtime_effects_ = nullptr;
    void *runtime_effects_context_ = nullptr;
    bool runtime_effects_active_ = false;

    bool transaction_active_ = false;
    AppConfig *transaction_store_ = nullptr;
    size_t transaction_accepted_ = 0;
    size_t transaction_changed_ = 0;
    uint32_t transaction_dirty_ = 0;
    AppConfigGroup invalid_group_ = AppConfigGroup::Count;
    uint32_t revision_ = 0;
};

}  // namespace aircannect
