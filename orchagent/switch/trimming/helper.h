#pragma once

#include <string>

#include "container.h"

class SwitchTrimmingHelper final
{
public:
    SwitchTrimmingHelper() = default;
    ~SwitchTrimmingHelper() = default;

    bool isSymDscpMode(const SwitchTrimming &cfg) const;

    const SwitchTrimming& getConfig() const;

    void setSize(sai_uint32_t value);
    void setDscpMode(sai_packet_trim_dscp_resolution_mode_t value);
    void setDscpValue(sai_uint8_t value);
    void setTcValue(sai_uint8_t value);
    void setTcCache(sai_uint8_t value);
    void setQueueMode(sai_packet_trim_queue_resolution_mode_t value);
    void setQueueIndex(sai_uint8_t value);

    bool parseTrimConfig(SwitchTrimming &cfg) const;

private:
    bool parseTrimSize(SwitchTrimming &cfg, const std::string &field, const std::string &value) const;
    bool parseTrimDscp(SwitchTrimming &cfg, const std::string &field, const std::string &value) const;
    bool parseTrimTc(SwitchTrimming &cfg, const std::string &field, const std::string &value) const;
    bool parseTrimQueue(SwitchTrimming &cfg, const std::string &field, const std::string &value) const;

    bool validateTrimConfig(SwitchTrimming &cfg) const;

private:
    SwitchTrimming cfg;
};
