#include "registration-broker-supervisor.hh"

#include <array>
#include <fcntl.h>
#include <sys/wait.h>

#include "nix/store/registration-broker.hh"
#include "nix/store/pathlocks.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/file-system.hh"
#include "nix/util/processes.hh"

namespace nix {

namespace {

std::pair<std::string, uint64_t> makeCredentials()
{
    std::array<unsigned char, 40> random{};
    AutoCloseFD source{::open("/dev/urandom", O_RDONLY | O_CLOEXEC)};
    if (!source)
        throw SysError("opening /dev/urandom for registration broker credentials");
    readFull(source.get(), reinterpret_cast<char *>(random.data()), random.size());

    static constexpr char hex[] = "0123456789abcdef";
    std::string cookie;
    cookie.reserve(64);
    for (size_t i = 0; i < 32; ++i) {
        cookie.push_back(hex[random[i] >> 4]);
        cookie.push_back(hex[random[i] & 0xf]);
    }
    uint64_t epoch = 0;
    for (size_t i = 32; i < random.size(); ++i)
        epoch = (epoch << 8) | random[i];
    if (epoch == 0)
        epoch = 1;
    return {std::move(cookie), epoch};
}

} // namespace

RegistrationBrokerSupervisor::RegistrationBrokerSupervisor(ref<WriteBackLocalStoreConfig> config)
    : config{std::move(config)}
{
    auto dbDir = this->config->stateDir.get() / "db";
    createDirs(dbDir);
    modeLock = openLockFile(dbDir / "write-back-mode.lock", true);
    if (!lockFile(modeLock.get(), ltWrite, false))
        throw Error("cannot start local-writeback while an ordinary local store or another write-back epoch is active");

    auto [cookie, epoch] = makeCredentials();
    RegistrationBrokerEndpoint endpoint{
        .socketPath = (this->config->stateDir.get() / "registration-broker" / "socket").string(),
        .cookie = std::move(cookie),
        .epoch = epoch,
    };

    Pipe ready;
    ready.create();
    control.create();
    auto child = startProcess(
        [config = this->config, endpoint, &ready, this] {
            ready.readSide.close();
            control.writeSide.close();
            try {
                RegistrationBrokerServer server{
                    static_cast<ref<const LocalStoreConfig>>(config),
                    endpoint,
                    config->brokerLimits(),
                    config->registrationReaderConnections.get(),
                    config->brokerFlusherConfig()};
                writeFull(ready.writeSide.get(), "R");
                ready.writeSide.close();
                char command;
                while (true) {
                    auto count = ::read(control.readSide.get(), &command, 1);
                    if (count == 1 || count == 0)
                        break;
                    if (errno != EINTR)
                        throw SysError("reading registration broker control pipe");
                }
                server.quiesce();
            } catch (...) {
                try {
                    writeFull(ready.writeSide.get(), "E");
                } catch (...) {
                }
                throw;
            }
        },
        ProcessOptions{.errorPrefix = "registration broker: ", .dieWithParent = true, .runExitHandlers = true});
    brokerPid = child;
    ready.writeSide.close();
    control.readSide.close();

    char status;
    try {
        readFull(ready.readSide.get(), &status, 1);
    } catch (...) {
        ::kill(brokerPid, SIGKILL);
        ::waitpid(brokerPid, nullptr, 0);
        brokerPid = -1;
        throw Error("registration broker exited before becoming ready");
    }
    if (status != 'R') {
        ::waitpid(brokerPid, nullptr, 0);
        brokerPid = -1;
        throw Error("registration broker failed during startup");
    }
    this->config->injectRegistrationBrokerEndpoint(endpoint);
    setEnv("_NIX_WRITE_BACK_BROKER_SOCKET", endpoint.socketPath.c_str());
    setEnv("_NIX_WRITE_BACK_BROKER_COOKIE", endpoint.cookie.c_str());
    auto epochString = std::to_string(endpoint.epoch);
    setEnv("_NIX_WRITE_BACK_BROKER_EPOCH", epochString.c_str());
}

RegistrationBrokerSupervisor::~RegistrationBrokerSupervisor()
{
    if (brokerPid == -1 || reaped)
        return;
    try {
        writeFull(control.writeSide.get(), "Q", false);
        control.writeSide.close();
    } catch (...) {
        ::kill(brokerPid, SIGKILL);
    }
    while (::waitpid(brokerPid, nullptr, 0) == -1 && errno == EINTR) {
    }
}

void RegistrationBrokerSupervisor::childReaped(int status) noexcept
{
    if (brokerPid == -1)
        return;
    reaped = true;
    printError("registration broker exited unexpectedly: %s", statusToString(status));
}

} // namespace nix
