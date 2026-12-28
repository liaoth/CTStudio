#pragma once

#include "DeviceInterfaces.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <utility>

namespace ct::acq {

struct OpcUaMotionOptions {
    std::string endpointUrl;
    std::string namespaceUri = "urn:BeckhoffAutomation:Ua:PLC1";
    std::string expectedServerUri = "urn:BeckhoffAutomation:TcOpcUaServer";
    std::string credentialTarget = "CTStudio/OPCUA/Motion";
    std::filesystem::path clientCertificate;
    std::filesystem::path clientPrivateKey;
    std::filesystem::path trustedServerCertificate;
    bool controlEnabled = false;
    bool anonymousAuthentication = false;
    double commissioningSpeedLimit = 0.5; // Linear mm/s.
    double trSpeedLimitDegPerSecond = 0.5;
    double tgSpeedLimitDegPerSecond = 15.0; // Filter wheel TG rotary axis (°/s, max 20).
    int staleThresholdMs = 2500; // PLC telemetry & safety freshness window (ms, clamped 500..10000).
    bool trFullRotationEnabled = false; // Explicit confirmation of full-turn mechanical travel.
    std::filesystem::path diagnosticLogPath;
    // Explicit constructor-only seam. Never exposed by deployment JSON or CLI.
    bool allowInsecureLoopbackForTests = false;
    std::function<std::pair<std::string, std::string>()> testCredentials;
};

struct PlcAxisBinding {
    AxisId id;
    int arrayIndex;
    const char *plcAxis;
    int ncAxisId;
    const char *functionBlock;
    const char *powerBlock;
    const char *unit;
    double minPosition;
    double maxPosition;
    double maxVelocity;
    double acceleration;
    bool hardwareLimits;
};

const std::array<PlcAxisBinding, 10> &plcAxisBindings();

// No QWidget, no simulator fallback. A single worker owns all UA client calls.
class OpcUaMotionController final {
public:
    explicit OpcUaMotionController(OpcUaMotionOptions options);
    ~OpcUaMotionController();
    MotionSnapshot snapshot() const;
    AxisConfig axisConfig(AxisId id) const;
    CommandResult connect();
    CommandResult disconnect();
    CommandResult startFreeRunningMove(const FreeRunningMove &, const CommandRequest &);
    CommandResult move(AxisId axis, double value, double speed, bool relative,
                       const CommandRequest &request);
    CommandResult moveSimultaneous(const std::vector<std::pair<AxisId, double>> &targets,
                                   double speed, const CommandRequest &request);
    CommandResult moveTrModulo(double angleDeg, double speed,
                               const CommandRequest &request);
    CommandResult jogStart(AxisId axis, int direction, double speed,
                           const CommandRequest &request);
    CommandResult jogStop(AxisId axis);
    void renewJogIntent(AxisId axis);
    CommandResult stopAll();
    CommandResult resetFault(const CommandRequest &request);
    CommandResult setSzDzCoupling(bool enabled, const CommandRequest &request, std::uint64_t confirmExistingEpoch = 0);
    void setSafetySnapshotCallback(std::function<void(const MotionSnapshot &)> callback);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Windows generic credentials: username and password are never deployment JSON.
bool storeMotionCredential(const std::string &target, const std::string &username,
                           const std::string &password, std::string &error);

} // namespace ct::acq
