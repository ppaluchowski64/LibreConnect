#include <Scanner.h>
#include <AddressResolver.h>
#include <DeviceInfo.h>
#include <chrono>
#include <vector>
#include <Events.h>
#include <ConnectionManager.h>
#include <ThreadPool.h>
#include <DebugLog.h>
#include <QNetworkInformation>

namespace
{
bool MatchesErrorCondition(const std::error_code& errorCode, const std::errc condition)
{
    return errorCode == std::make_error_code(condition) ||
           errorCode.default_error_condition() == std::make_error_condition(condition);
}

bool IsTransientScannerNetworkError(const std::error_code& errorCode)
{
    return MatchesErrorCondition(errorCode, std::errc::host_unreachable) ||
           MatchesErrorCondition(errorCode, std::errc::network_unreachable) ||
           MatchesErrorCondition(errorCode, std::errc::network_down) ||
           MatchesErrorCondition(errorCode, std::errc::address_not_available);
}
}

LanDeviceScanner* LanDeviceScanner::s_instance{nullptr};

LanDeviceScanner::LanDeviceScanner() : m_context(ThreadPool::GetContext()), m_strand(asio::make_strand(m_context)), m_outSocket(nullptr), m_inSocket(nullptr) {
    const auto netInstance = QNetworkInformation::instance();
    if (netInstance == nullptr) {
        Debug::LogWarning("LanDeviceScanner: QNetworkInformation instance unavailable; transport change restarts disabled");
        return;
    }

    QObject::connect(netInstance, &QNetworkInformation::transportMediumChanged, [this]() {
        if (!m_isScanning.load()) {
            return;
        }

        Debug::Log("LanDeviceScanner: transport medium changed, restarting scan");
        RestartScan();
    });
}

void LanDeviceScanner::EndScan() {
    if (s_instance == nullptr) {
        Debug::Log("LanDeviceScanner::EndScan ignored: scanner instance is null");
        return;
    }

    if (!s_instance->m_isScanning.load()) {
        Debug::Log("LanDeviceScanner::EndScan ignored: scanner is not active");
        return;
    }

    Debug::Log("LanDeviceScanner::EndScan requested");
    asio::co_spawn(s_instance->m_strand, s_instance->Co_LeaveMulticastGroup(), asio::detached);
}

void LanDeviceScanner::RestartScan() {
    if (s_instance == nullptr) {
        Debug::Log("LanDeviceScanner::RestartScan ignored: scanner instance is null");
        return;
    }

    Debug::Log("LanDeviceScanner::RestartScan requested");
    asio::co_spawn(s_instance->m_strand, s_instance->Co_RestartScan(), asio::detached);
}

void LanDeviceScanner::BeginScan(const Options& options) {
    if (s_instance == nullptr) {
        s_instance = new LanDeviceScanner();
        Debug::Log("LanDeviceScanner::BeginScan created scanner instance");
    }

    const bool optionsChanged = s_instance->m_options.transmitProbes != options.transmitProbes ||
                                s_instance->m_options.emitEvents != options.emitEvents;
    s_instance->m_options = options;

    if (s_instance->m_isScanning.load()) {
        if (optionsChanged) {
            Debug::Log(
                "LanDeviceScanner::BeginScan options changed while active; restarting scan (transmitProbes: {}, emitEvents: {})",
                s_instance->m_options.transmitProbes,
                s_instance->m_options.emitEvents
            );
            RestartScan();
            return;
        }

        Debug::Log("LanDeviceScanner::BeginScan ignored: scanner already active");
        return;
    }

    {
        std::lock_guard<std::mutex> lock(s_instance->m_mutex);
        s_instance->m_discoveredDevices.clear();
        s_instance->m_devicesLastProbe.clear();
    }
    Debug::Log(
        "LanDeviceScanner::BeginScan started (transmitProbes: {}, emitEvents: {})",
        s_instance->m_options.transmitProbes,
        s_instance->m_options.emitEvents
    );

    asio::co_spawn(s_instance->m_strand, s_instance->Co_JoinMulticastGroup(), asio::detached);
}

std::vector<DeviceInfo> LanDeviceScanner::GetDiscoveredDevices() {
    if (s_instance == nullptr) {
        s_instance = new LanDeviceScanner();
        Debug::Log("LanDeviceScanner::GetDiscoveredDevices created scanner instance");
    }

    const int64_t currentTime = GetTimeMS();
    constexpr int64_t maxProbeAgeMs = 6000;

    std::lock_guard<std::mutex> lock(s_instance->m_mutex);
    const size_t previousCount = s_instance->m_discoveredDevices.size();

    std::erase_if(s_instance->m_discoveredDevices, [&](const DeviceInfo& deviceInfo) {
        const auto it = s_instance->m_devicesLastProbe.find(deviceInfo.deviceID);
        if (it == s_instance->m_devicesLastProbe.end() || (currentTime - it->second) >= maxProbeAgeMs) {
            if (it != s_instance->m_devicesLastProbe.end()) {
                s_instance->m_devicesLastProbe.erase(it);
            }
            return true;
        }

        return false;
    });

    const size_t removed = previousCount - s_instance->m_discoveredDevices.size();
    if (removed > 0) {
        Debug::Log("LanDeviceScanner::GetDiscoveredDevices removed stale devices: {} (remaining: {})", removed, s_instance->m_discoveredDevices.size());
    }

    return s_instance->m_discoveredDevices;
}

asio::awaitable<void> LanDeviceScanner::Co_RestartScan() const {
    if (!m_isScanning.load()) {
        Debug::Log("LanDeviceScanner::Co_RestartScan scanner not active, starting new scan");
        BeginScan(m_options);
        co_return;
    }

    Debug::Log("LanDeviceScanner::Co_RestartScan restarting active scan");
    co_await s_instance->Co_LeaveMulticastGroup();
    BeginScan(m_options);
}

asio::awaitable<void> LanDeviceScanner::Co_JoinMulticastGroup() {
    try {
        co_await Co_LeaveMulticastGroup();
        const uint64_t generation = m_scanGeneration.fetch_add(1) + 1;
        const std::vector<IPAddress> addresses = AddressResolver::GetAllPrivateIPv4();
        Debug::Log("LanDeviceScanner::Co_JoinMulticastGroup private IPv4 interfaces: {}", addresses.size());

        m_isScanning.store(true);

        std::shared_ptr<UDPSocket> outSocket;
        if (m_options.transmitProbes) {
            outSocket = std::make_shared<UDPSocket>(m_context);
            outSocket->open(asio::ip::udp::v4());
            outSocket->bind(asio::ip::udp::endpoint(asio::ip::address_v4::any(), 0));
            outSocket->set_option(asio::ip::multicast::enable_loopback(false));
            outSocket->set_option(asio::socket_base::reuse_address(true));
            outSocket->set_option(asio::ip::multicast::hops(1));
            m_outSocket = outSocket;
        }

        std::shared_ptr<UDPSocket> inSocket = std::make_shared<UDPSocket>(m_context);
        inSocket->open(asio::ip::udp::v4());
        inSocket->set_option(asio::socket_base::reuse_address(true));
        inSocket->set_option(asio::ip::multicast::enable_loopback(false));

#ifdef SO_REUSEPORT
        int reuse = 1;
        if (outSocket != nullptr) {
            ::setsockopt(outSocket->native_handle(), SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));
        }
        ::setsockopt(inSocket->native_handle(), SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));
#endif

        inSocket->bind(UDPEndpoint(asio::ip::address_v4::any(), DEVICE_DISCOVERY_MULTICAST_PORT));
        m_inSocket = inSocket;

        for (const auto& address : addresses) {
            if (address.is_loopback()) {
                continue;
            }

            Debug::Log("LanDeviceScanner::Co_JoinMulticastGroup joining multicast on {}", address.to_string());
            try {
                inSocket->set_option(asio::ip::multicast::join_group(DEVICE_DISCOVERY_MULTICAST_ADDRESS, address.to_v4()));
            } catch (const std::system_error& joinError) {
                if (joinError.code() == asio::error::address_in_use) {
                    continue;
                }

                if (IsTransientScannerNetworkError(joinError.code())) {
                    continue;
                }

                throw;
            }
        }

        if (m_options.transmitProbes && outSocket) {
            asio::co_spawn(m_strand, Co_SendProbes(generation, outSocket), asio::detached);
        }

        asio::co_spawn(m_strand, Co_ReceiveResponses(generation, inSocket), asio::detached);
        Debug::Log(
            "LanDeviceScanner::Co_JoinMulticastGroup joined multicast group and started scanner tasks (transmitProbes: {})",
            m_options.transmitProbes
        );

    } catch (const std::system_error& errorCode) {
        Debug::LogError("LanDeviceScanner::Co_JoinMulticastGroup failed: {}", errorCode.what());
        ProcessError(errorCode);
    }

    co_return;
}

asio::awaitable<void> LanDeviceScanner::Co_LeaveMulticastGroup() {
    try {
        Debug::Log("LanDeviceScanner::Co_LeaveMulticastGroup stopping scan");
        m_isScanning.store(false);
        m_scanGeneration.fetch_add(1);

        if (m_inSocket != nullptr) {
            std::error_code ec;
            if (m_inSocket->is_open()) {
                m_inSocket->cancel(ec);
                ec.clear();
                m_inSocket->close(ec);
            }
            m_inSocket.reset();
        }

        if (m_outSocket != nullptr) {
            std::error_code ec;
            if (m_outSocket->is_open()) {
                m_outSocket->cancel(ec);
                ec.clear();
                m_outSocket->close(ec);
            }
            m_outSocket.reset();
        }

    } catch (const std::system_error& errorCode) {
        ProcessError(errorCode);
    }

    co_return;
}

asio::awaitable<void> LanDeviceScanner::Co_SendProbes(const uint64_t generation, const std::shared_ptr<UDPSocket> outSocket) const {
    Debug::Log("LanDeviceScanner started sending probes");

    try {
        const UDPEndpoint multicastEndpoint(DEVICE_DISCOVERY_MULTICAST_ADDRESS, DEVICE_DISCOVERY_MULTICAST_PORT);
        asio::steady_timer timer(m_context);
        std::vector<uint8_t> buffer;
        std::vector<IPAddress> cachedAddresses;
        uint32_t probeCount = 0;

        while (m_isScanning.load() && generation == m_scanGeneration.load() && outSocket && outSocket->is_open()) {
            // Refresh interface list every 5 probes (~5-12s) instead of every single second.
            if (cachedAddresses.empty() || (probeCount % 5) == 0) {
                cachedAddresses = AddressResolver::GetAllPrivateIPv4();
            }

            const DeviceInfo deviceInfo = DeviceInfo::GetThisDeviceInfo();
            const size_t serializedSize = deviceInfo.GetSerializedSize();
            buffer.resize(serializedSize);
            size_t offset = 0;
            deviceInfo.Serialize(buffer, offset);

            const asio::const_buffer constBuffer(buffer.data(), buffer.size());

            for (const auto& address : cachedAddresses) {
                if (!m_isScanning.load() || generation != m_scanGeneration.load() || !outSocket->is_open()) {
                    co_return;
                }
                if (address.is_loopback()) {
                    continue;
                }

                std::error_code setOptionError;
                outSocket->set_option(asio::ip::multicast::outbound_interface(address.to_v4()), setOptionError);
                if (setOptionError) {
                    if (IsTransientScannerNetworkError(setOptionError)) {
                        continue;
                    }
                    throw std::system_error(setOptionError);
                }

                std::error_code sendError;
                co_await outSocket->async_send_to(
                    constBuffer,
                    multicastEndpoint,
                    asio::redirect_error(asio::use_awaitable, sendError)
                );
                if (sendError) {
                    if (sendError == asio::error::operation_aborted) {
                        co_return;
                    }
                    if (IsTransientScannerNetworkError(sendError)) {
                        continue;
                    }
                    throw std::system_error(sendError);
                }
            }

            ++probeCount;
            // Fast 1s probes for first 8 seconds for instant discovery, then relax to 2.5s to save mobile battery/radio.
            const auto interval = (probeCount < 8)
                ? std::chrono::milliseconds(1000)
                : std::chrono::milliseconds(2500);
            timer.expires_after(interval);
            std::error_code timerEc;
            co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, timerEc));
            if (timerEc == asio::error::operation_aborted) {
                co_return;
            }
        }

    } catch (const std::system_error& errorCode) {
        if (errorCode.code() != asio::error::operation_aborted) {
            ProcessError(errorCode);
        }
    }

    Debug::Log("LanDeviceScanner stopped sending probes");
}

asio::awaitable<void> LanDeviceScanner::Co_ReceiveResponses(const uint64_t generation, const std::shared_ptr<UDPSocket> inSocket) {
    constexpr size_t RECEIVE_BUFFER_SIZE_ = 1024;

    Debug::Log("LanDeviceScanner started receiving probes");

    try {
        DeviceInfo device{};
        std::vector<uint8_t> buffer(RECEIVE_BUFFER_SIZE_);

        while (m_isScanning.load() && generation == m_scanGeneration.load() && inSocket && inSocket->is_open()) {
            buffer.resize(RECEIVE_BUFFER_SIZE_);
            asio::mutable_buffer mutableBuffer(buffer.data(), buffer.size());
            UDPEndpoint senderEndpoint;

            std::error_code ec;
            const size_t receivedBytes = co_await inSocket->async_receive_from(
                mutableBuffer,
                senderEndpoint,
                asio::redirect_error(asio::use_awaitable, ec)
            );
            if (ec) {
                if (ec == asio::error::operation_aborted || !m_isScanning.load() || generation != m_scanGeneration.load()) {
                    break;
                }
                throw std::system_error(ec);
            }

            buffer.resize(receivedBytes);

            std::size_t offset = 0;
            try {
                device.Deserialize(buffer, offset);
            } catch (...) {
                continue;
            }

            device.deviceAddress = senderEndpoint.address().to_string();

            {
                std::lock_guard<std::mutex> lock(m_mutex);
                auto it = std::ranges::find_if(m_discoveredDevices, [&](const auto& d) { return d.deviceID == device.deviceID; });
                if (it != m_discoveredDevices.end()) {
                    *it = device;
                } else {
                    m_discoveredDevices.push_back(device);
                    Debug::Log("LanDeviceScanner::Co_ReceiveResponses discovered new device {} ({}:{})", boost::uuids::to_string(device.deviceID), device.deviceAddress, device.deviceAddressPort);
                }

                m_devicesLastProbe[device.deviceID] = GetTimeMS();
            }
        }

    } catch (const std::system_error& errorCode) {
        if (errorCode.code() != asio::error::operation_aborted) {
            ProcessError(errorCode);
        }
    }

    Debug::Log("LanDeviceScanner stopped receiving probes");
}

void LanDeviceScanner::ProcessError(const asio::system_error& error) const {
    HandleAsioError(error.code());

    if (!m_options.emitEvents) {
        return;
    }

    const std::unique_ptr<QEvent> event = std::make_unique<ScannerErrorEvent>(error.code());
    ConnectionManager::SendEvent(event);
}

int64_t LanDeviceScanner::GetTimeMS() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
    ).count();
}
