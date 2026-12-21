#pragma once

#include <QWidget>

#include <atomic>
#include <functional>
#include <memory>
#include <thread>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTabWidget;

namespace ct {
namespace acq {
class AcquisitionRuntime;
struct CommandResult;
}

class DeviceManagementPage final : public QWidget {
    Q_OBJECT
public:
    explicit DeviceManagementPage(acq::AcquisitionRuntime *runtime,
                                  QWidget *parent = nullptr);
    ~DeviceManagementPage() override;

    void selectTab(int index);
    void refreshFromRuntime();
    void detachRuntime();

    std::function<void(const QString &msg, bool error)> onStatusFeedback;
    std::function<void(int tabIndex)> onOpenS300Advanced;
    std::function<void(int tabIndex)> onOpenVarexAdvanced;

private:
    QWidget *buildMotionTab();
    QWidget *buildSourceTab();
    QWidget *buildDetectorTab();
    void loadAllConfigsFromRuntime();
    void runAsync(const QString &busyMsg,
                  std::function<acq::CommandResult()> work,
                  const QString &okMsg);

    acq::AcquisitionRuntime *runtime_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> opInFlight_{false};
    std::thread opWorker_;

    QTabWidget *tabs_ = nullptr;
    QLabel *heroPlcChip_ = nullptr;
    QLabel *heroSrcChip_ = nullptr;
    QLabel *heroDetChip_ = nullptr;
    QPushButton *connectAllBtn_ = nullptr;
    QPushButton *disconnectAllBtn_ = nullptr;
    QPushButton *refreshAllBtn_ = nullptr;

    // Tab 0: Motion PLC (OPC-UA)
    QLabel *plcStateChip_ = nullptr;
    QLabel *plcInfoLabel_ = nullptr;
    QPushButton *plcConnectBtn_ = nullptr;
    QCheckBox *plcRealCheck_ = nullptr;
    QLineEdit *plcEndpointEdit_ = nullptr;
    QComboBox *plcAuthCombo_ = nullptr;
    QLineEdit *plcCredEdit_ = nullptr;
    QLineEdit *plcNamespaceEdit_ = nullptr;
    QLineEdit *plcServerUriEdit_ = nullptr;
    QLineEdit *plcClientCertEdit_ = nullptr;
    QLineEdit *plcClientKeyEdit_ = nullptr;
    QLineEdit *plcServerCertEdit_ = nullptr;
    QCheckBox *plcControlEnabledCheck_ = nullptr;
    QCheckBox *plcTrFullRotCheck_ = nullptr;
    QDoubleSpinBox *plcLinearLimitSpin_ = nullptr;
    QDoubleSpinBox *plcTrLimitSpin_ = nullptr;
    QDoubleSpinBox *plcTgLimitSpin_ = nullptr;
    QPushButton *plcSaveBtn_ = nullptr;

    // Tab 1: X-RAY WorX S300 Source
    QLabel *s300StateChip_ = nullptr;
    QLabel *s300InfoLabel_ = nullptr;
    QPushButton *s300ConnectBtn_ = nullptr;
    QPushButton *s300AdvancedBtn_ = nullptr;
    QCheckBox *s300RealCheck_ = nullptr;
    QLineEdit *s300IpEdit_ = nullptr;
    QLineEdit *s300ProgIdEdit_ = nullptr;
    QLineEdit *s300SerialEdit_ = nullptr;
    QCheckBox *s300TubeInterlockCheck_ = nullptr;
    QPushButton *s300SaveBtn_ = nullptr;

    // Tab 2: Varex 4343HE Detector
    QLabel *d4343StateChip_ = nullptr;
    QLabel *d4343InfoLabel_ = nullptr;
    QPushButton *d4343ConnectBtn_ = nullptr;
    QPushButton *d4343AdvancedBtn_ = nullptr;
    QCheckBox *d4343RealCheck_ = nullptr;
    QLineEdit *d4343SerialEdit_ = nullptr;
    QLineEdit *d4343SdkDirEdit_ = nullptr;
    QLineEdit *d4343CfgDirEdit_ = nullptr;
    QLineEdit *d4343WorkDirEdit_ = nullptr;
    QPushButton *d4343SaveBtn_ = nullptr;

    bool configsLoaded_ = false;
};

} // namespace ct
