#pragma once
///@file

#include <functional>
#include <memory>
#include <optional>

#include "nix/store/local-store.hh"
#include "nix/store/registration-broker-database.hh"

namespace nix {

struct RegistrationBrokerServerTestHooks
{
    std::optional<uint64_t> expectedPeerUid;
    std::function<void(Descriptor)> afterListenerCreated;
    std::function<void(Descriptor)> afterConnectionAccepted;
    std::function<void(RegistrationBrokerOp)> beforeDispatch;
    std::function<bool(RegistrationBrokerOp)> disconnectBeforeDispatch;
    std::function<void()> afterFatal;
    std::function<void(size_t)> afterHandlerCountChanged;
};

class RegistrationBrokerServer
{
    struct Impl;
    std::unique_ptr<Impl> impl;

public:
    RegistrationBrokerServer(
        ref<const LocalStoreConfig> config,
        RegistrationBrokerEndpoint endpoint,
        RegistrationBrokerLimits limits = {},
        size_t readerConnections = 8,
        RegistrationBrokerFlusherConfig flusherConfig = {},
        RegistrationBrokerFlusherTestHooks flusherTestHooks = {},
        RegistrationBrokerServerTestHooks serverTestHooks = {});
    ~RegistrationBrokerServer();

    RegistrationBrokerServer(const RegistrationBrokerServer &) = delete;
    RegistrationBrokerServer & operator=(const RegistrationBrokerServer &) = delete;

    void quiesce();
};

} // namespace nix
