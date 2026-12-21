#pragma once
#include <QString>
#include <QList>
#include <functional>
#include <memory>
namespace ct::acq {
enum class SavePhase { Waiting, Writing, Saved, Failed, Incomplete };
struct SaveRow {
    QString task, path, type, angle, error;
    quint64 sequence = 0, bytes = 0;
    SavePhase phase = SavePhase::Waiting;
};
struct SaveStats {
    quint64 used = 0, capacity = 0, pending = 0, tasks = 0, failures = 0, written = 0, remaining = 0;
    quint64 submittedSeq = 0;
    bool pressure = false;
};
struct SystemMemoryInfo {
    quint64 totalPhys = 0;
    quint64 availPhys = 0;
};
class ImageSaveService {
  public:
    using MemoryReader = std::function<SystemMemoryInfo()>;
    static ImageSaveService &instance();
    explicit ImageSaveService(int gib = 64);
    void configure(int gib);
    // P1-1: Injectable memory reader (default reads OS physical memory) & dynamic reserve policy.
    void setMemoryReader(MemoryReader reader);
    static quint64 computeSystemReserveBytes(quint64 totalPhys, quint64 configuredCapacity);
    SaveStats stats() const;
    bool canFit(quint64 bytes) const;
    bool canResume() const;
    quint64 reserved(const QString &root) const;
    void reserveDisk(const QString &task, const QString &root, quint64 bytes);
    void releaseDisk(const QString &task);
    // A failed operation remains at the head of its own FIFO until explicit retry.
    bool submit(QString task, quint64 bytes, std::function<QString(QString)> work, SaveRow row = {},
                bool autoCommit = false, bool control = false);
    void update(QString task, quint64 seq, SavePhase phase, QString path = {}, quint64 bytes = 0);
    void incomplete(QString task, QString reason);
    void accountWrite(quint64 bytes);
    bool failed(QString task) const;
    void retry(QString task, QString newRoot = {});
    void clearSaved();
    void discardOnExit();
    bool discarding() const;
    struct Changes {
        bool reset = false;
        QList<std::pair<int, SaveRow>> rows;
    };
    Changes takeChanges();
    ~ImageSaveService();

  private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
} // namespace ct::acq
