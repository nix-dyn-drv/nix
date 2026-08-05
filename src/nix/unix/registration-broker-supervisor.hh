#pragma once

#include <sys/types.h>

#include "nix/store/write-back-local-store.hh"
#include "nix/util/file-descriptor.hh"

namespace nix {

class RegistrationBrokerSupervisor
{
    ref<WriteBackLocalStoreConfig> config;
    AutoCloseFD modeLock;
    Pipe control;
    pid_t brokerPid = -1;
    bool reaped = false;

public:
    explicit RegistrationBrokerSupervisor(ref<WriteBackLocalStoreConfig> config);
    ~RegistrationBrokerSupervisor();

    RegistrationBrokerSupervisor(const RegistrationBrokerSupervisor &) = delete;
    RegistrationBrokerSupervisor & operator=(const RegistrationBrokerSupervisor &) = delete;

    pid_t pid() const noexcept { return brokerPid; }
    void childReaped(int status) noexcept;
};

} // namespace nix
