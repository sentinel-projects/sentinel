// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/resource/ResourceBudget.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QLibrary>
#include <QRegularExpression>
#include <QStorageInfo>
#include <algorithm>

namespace sentinel::core {

namespace {

constexpr qint64 kCpuReadingMaxAgeMs = 10000;

QByteArray readSmall(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return file.read(64 * 1024);
}

std::optional<qint64> readInteger(const QString& path) {
    const QByteArray text = readSmall(path).trimmed();
    bool ok = false;
    const qint64 value = text.toLongLong(&ok, 0);
    return ok ? std::optional<qint64>(value) : std::nullopt;
}

QJsonValue optionalJson(const std::optional<qint64>& value) {
    return value ? QJsonValue(double(*value)) : QJsonValue();
}
QJsonValue optionalJson(const std::optional<double>& value) {
    return value ? QJsonValue(*value) : QJsonValue();
}

QStringList subdirectories(const QString& path) {
    return QDir(path).entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::System, QDir::Name);
}

QString ueventValue(const QString& device, const QByteArray& key) {
    for (const QByteArray& line : readSmall(device + QStringLiteral("/uevent")).split('\n'))
        if (line.startsWith(key))
            return QString::fromLatin1(line.mid(key.size()).trimmed());
    return {};
}

} // namespace

int ResourceBudget::computeGpuIndex() const {
    int best = -1;
    auto rank = [](const GpuBudget& gpu) {
        if (gpu.sharedMemory)
            return qint64(0);
        if (gpu.vendorId == QLatin1String("0x10de"))
            return std::numeric_limits<qint64>::max();
        return gpu.vramTotalBytes.value_or(1);
    };
    for (int i = 0; i < gpus.size(); ++i)
        if (best < 0 || rank(gpus.at(i)) > rank(gpus.at(best)))
            best = i;
    return best;
}

QJsonObject resourceBudgetJson(const ResourceBudget& budget) {
    QJsonArray gpus;
    for (const auto& gpu : budget.gpus)
        gpus.append(
            QJsonObject{{QStringLiteral("pci_address"), gpu.pciAddress},
                        {QStringLiteral("name"), gpu.name},
                        {QStringLiteral("vendor_id"), gpu.vendorId},
                        {QStringLiteral("driver"), gpu.driver},
                        {QStringLiteral("asleep"), gpu.asleep},
                        {QStringLiteral("shared_memory"), gpu.sharedMemory},
                        {QStringLiteral("busy_percent"), optionalJson(gpu.busyPercent)},
                        {QStringLiteral("vram_used_bytes"), optionalJson(gpu.vramUsedBytes)},
                        {QStringLiteral("vram_total_bytes"), optionalJson(gpu.vramTotalBytes)},
                        {QStringLiteral("temperature_c"), optionalJson(gpu.temperatureC)}});
    return {
        {QStringLiteral("cpu"),
         QJsonObject{{QStringLiteral("percent"), optionalJson(budget.cpuPercent)},
                     {QStringLiteral("temperature_c"), optionalJson(budget.cpuTemperatureC)}}},
        {QStringLiteral("memory"),
         QJsonObject{{QStringLiteral("total_bytes"), optionalJson(budget.ramTotalBytes)},
                     {QStringLiteral("available_bytes"), optionalJson(budget.ramAvailableBytes)}}},
        {QStringLiteral("power"),
         QJsonObject{{QStringLiteral("battery_present"), budget.batteryPresent},
                     {QStringLiteral("on_battery"),
                      budget.onBattery ? QJsonValue(*budget.onBattery) : QJsonValue()},
                     {QStringLiteral("battery_percent"), optionalJson(budget.batteryPercent)}}},
        {QStringLiteral("disk"),
         QJsonObject{{QStringLiteral("total_bytes"), optionalJson(budget.diskTotalBytes)},
                     {QStringLiteral("available_bytes"), optionalJson(budget.diskAvailableBytes)}}},
        {QStringLiteral("gpus"), gpus},
        {QStringLiteral("compute_gpu"), budget.computeGpuIndex()}};
}

namespace budget {

std::optional<CpuTimes> parseProcStat(const QByteArray& text) {
    for (const QByteArray& line : text.split('\n')) {
        if (!line.startsWith("cpu "))
            continue;
        const QList<QByteArray> fields = line.simplified().split(' ');
        // cpu user nice system idle iowait irq softirq steal [guest guest_nice]
        if (fields.size() < 5)
            return std::nullopt;
        CpuTimes times;
        // guest and guest_nice are already counted in user and nice.
        const int last = std::min<int>(int(fields.size()), 9);
        for (int i = 1; i < last; ++i) {
            bool ok = false;
            const quint64 value = fields.at(i).toULongLong(&ok);
            if (!ok)
                return std::nullopt;
            times.total += value;
            if (i == 4 || i == 5) // idle, iowait
                times.idle += value;
        }
        return times;
    }
    return std::nullopt;
}

std::optional<double> cpuPercent(const CpuTimes& before, const CpuTimes& now) {
    if (now.total <= before.total || now.idle < before.idle)
        return std::nullopt;
    const double total = double(now.total - before.total);
    const double idle = double(now.idle - before.idle);
    return std::clamp((total - idle) / total * 100.0, 0.0, 100.0);
}

std::optional<MemoryInfo> parseMemInfo(const QByteArray& text) {
    std::optional<qint64> total;
    std::optional<qint64> available;
    for (const QByteArray& line : text.split('\n')) {
        const QList<QByteArray> fields = line.simplified().split(' ');
        if (fields.size() < 2)
            continue;
        bool ok = false;
        const qint64 kib = fields.at(1).toLongLong(&ok);
        if (!ok)
            continue;
        if (fields.at(0) == "MemTotal:")
            total = kib * 1024;
        else if (fields.at(0) == "MemAvailable:")
            available = kib * 1024;
    }
    if (!total || !available || *total <= 0)
        return std::nullopt;
    return MemoryInfo{*total, *available};
}

std::optional<double> cpuTemperature(const QString& sysRoot) {
    const QString hwmon = sysRoot + QStringLiteral("/class/hwmon");
    for (const QString& entry : subdirectories(hwmon)) {
        const QString dir = hwmon + QLatin1Char('/') + entry;
        const QByteArray name = readSmall(dir + QStringLiteral("/name")).trimmed();
        if (name != "k10temp" && name != "coretemp")
            continue;
        // Prefer the package sensor (Tctl/Tdie on AMD, "Package id 0" on Intel), else temp1.
        std::optional<qint64> chosen;
        for (int i = 1; i <= 16; ++i) {
            const QString prefix = dir + QStringLiteral("/temp%1_").arg(i);
            const auto value = readInteger(prefix + QStringLiteral("input"));
            if (!value)
                continue;
            const QByteArray label = readSmall(prefix + QStringLiteral("label")).trimmed();
            if (label == "Tctl" || label == "Tdie" || label.startsWith("Package")) {
                chosen = value;
                break;
            }
            if (!chosen)
                chosen = value;
        }
        if (chosen)
            return double(*chosen) / 1000.0;
    }
    return std::nullopt;
}

PowerState powerState(const QString& sysRoot) {
    PowerState state;
    const QString supplies = sysRoot + QStringLiteral("/class/power_supply");
    bool sawMains = false;
    bool mainsOnline = false;
    bool discharging = false;
    for (const QString& entry : subdirectories(supplies)) {
        const QString dir = supplies + QLatin1Char('/') + entry;
        const QByteArray type = readSmall(dir + QStringLiteral("/type")).trimmed();
        if (type == "Battery") {
            // Peripheral batteries (mouse, headset) report scope "Device".
            if (readSmall(dir + QStringLiteral("/scope")).trimmed() == "Device")
                continue;
            if (readSmall(dir + QStringLiteral("/present")).trimmed() == "0")
                continue;
            state.batteryPresent = true;
            if (const auto capacity = readInteger(dir + QStringLiteral("/capacity")))
                state.batteryPercent = double(std::clamp<qint64>(*capacity, 0, 100));
            discharging = discharging ||
                          readSmall(dir + QStringLiteral("/status")).trimmed() == "Discharging";
        } else if (type == "Mains") {
            sawMains = true;
            mainsOnline =
                mainsOnline || readSmall(dir + QStringLiteral("/online")).trimmed() == "1";
        }
    }
    if (state.batteryPresent)
        state.onBattery = sawMains ? !mainsOnline : discharging;
    else
        state.onBattery = false;
    return state;
}

} // namespace budget

namespace {

// NVML, loaded at run time.
class NvmlManagement final : public INvidiaManagement {
public:
    ~NvmlManagement() override {
        if (initialised_ && shutdown_)
            shutdown_();
    }

    std::optional<Reading> read(const QString& pciAddress) override {
        if (!load())
            return std::nullopt;
        void* device = nullptr;
        if (handleByBus_(pciAddress.toLatin1().constData(), &device) != 0) {
            unsigned int count = 0;
            // Fall back to the only NVIDIA GPU when the address form is not accepted.
            if (count_(&count) != 0 || count != 1 || handleByIndex_(0, &device) != 0)
                return std::nullopt;
        }
        Reading reading;
        char name[96] = {};
        if (name_(device, name, sizeof(name)) == 0)
            reading.name = QString::fromUtf8(name).remove(QStringLiteral("NVIDIA ")).trimmed();
        Utilization utilization{};
        if (utilization_(device, &utilization) == 0)
            reading.busyPercent = double(utilization.gpu);
        Memory memory{};
        if (memory_(device, &memory) == 0) {
            reading.vramUsedBytes = qint64(memory.used);
            reading.vramTotalBytes = qint64(memory.total);
        }
        unsigned int celsius = 0;
        if (temperature_(device, 0 /* NVML_TEMPERATURE_GPU */, &celsius) == 0)
            reading.temperatureC = double(celsius);
        return reading;
    }

private:
    struct Utilization {
        unsigned int gpu;
        unsigned int memory;
    };
    struct Memory {
        unsigned long long total;
        unsigned long long free;
        unsigned long long used;
    };

    template <typename T> bool resolve(T& target, const char* symbol) {
        target = reinterpret_cast<T>(library_.resolve(symbol));
        return target != nullptr;
    }

    bool load() {
        if (tried_)
            return initialised_;
        tried_ = true;
        library_.setFileNameAndVersion(QStringLiteral("nvidia-ml"), 1);
        if (!library_.load())
            return false;
        if (!resolve(init_, "nvmlInit_v2") || !resolve(shutdown_, "nvmlShutdown") ||
            !resolve(count_, "nvmlDeviceGetCount_v2") ||
            !resolve(handleByIndex_, "nvmlDeviceGetHandleByIndex_v2") ||
            !resolve(handleByBus_, "nvmlDeviceGetHandleByPciBusId_v2") ||
            !resolve(name_, "nvmlDeviceGetName") ||
            !resolve(utilization_, "nvmlDeviceGetUtilizationRates") ||
            !resolve(memory_, "nvmlDeviceGetMemoryInfo") ||
            !resolve(temperature_, "nvmlDeviceGetTemperature"))
            return false;
        initialised_ = init_() == 0;
        return initialised_;
    }

    QLibrary library_;
    bool tried_ = false;
    bool initialised_ = false;
    int (*init_)() = nullptr;
    int (*shutdown_)() = nullptr;
    int (*count_)(unsigned int*) = nullptr;
    int (*handleByIndex_)(unsigned int, void**) = nullptr;
    int (*handleByBus_)(const char*, void**) = nullptr;
    int (*name_)(void*, char*, unsigned int) = nullptr;
    int (*utilization_)(void*, Utilization*) = nullptr;
    int (*memory_)(void*, Memory*) = nullptr;
    int (*temperature_)(void*, int, unsigned int*) = nullptr;
};

} // namespace

std::unique_ptr<INvidiaManagement> makeNvidiaManagement() {
    return std::make_unique<NvmlManagement>();
}

ResourceBudgetSampler::ResourceBudgetSampler()
    : ResourceBudgetSampler(Roots{}, makeNvidiaManagement()) {}

ResourceBudgetSampler::ResourceBudgetSampler(Roots roots, std::unique_ptr<INvidiaManagement> nvidia)
    : roots_(std::move(roots)), nvidia_(std::move(nvidia)) {
    if (roots_.diskPath.isEmpty())
        roots_.diskPath = QDir::homePath();
}

ResourceBudgetSampler::~ResourceBudgetSampler() = default;

void ResourceBudgetSampler::enumerateGpus() {
    cards_ = QList<Card>{};
    static const QRegularExpression cardPattern(QStringLiteral("^card\\d+$"));
    const QString drm = roots_.sysRoot + QStringLiteral("/class/drm");
    QStringList seen;
    for (const QString& card : subdirectories(drm)) {
        if (!cardPattern.match(card).hasMatch())
            continue;
        const QString device = drm + QLatin1Char('/') + card + QStringLiteral("/device");
        Card entry;
        entry.devicePath = device;
        entry.identity.vendorId =
            QString::fromLatin1(readSmall(device + QStringLiteral("/vendor")).trimmed()).toLower();
        if (entry.identity.vendorId.isEmpty())
            continue;
        // In sysfs `device` links to the PCI device directory, named by its address.
        entry.identity.pciAddress = QFileInfo(QFileInfo(device).canonicalFilePath()).fileName();
        if (entry.identity.pciAddress.isEmpty() ||
            entry.identity.pciAddress == QLatin1String("device"))
            entry.identity.pciAddress = ueventValue(device, "PCI_SLOT_NAME=");
        if (entry.identity.pciAddress.isEmpty())
            entry.identity.pciAddress = card;
        if (seen.contains(entry.identity.pciAddress))
            continue;
        seen << entry.identity.pciAddress;
        entry.identity.driver =
            QFileInfo(QFileInfo(device + QStringLiteral("/driver")).canonicalFilePath()).fileName();
        if (entry.identity.driver.isEmpty())
            entry.identity.driver = ueventValue(device, "DRIVER=");
        const bool intel = entry.identity.vendorId == QLatin1String("0x8086");
        // Intel's integrated GPU always sits at 00:02.0; its memory is system RAM.
        entry.identity.sharedMemory =
            intel && entry.identity.pciAddress.endsWith(QLatin1String("00:02.0"));
        entry.identity.name =
            entry.identity.vendorId == QLatin1String("0x10de")   ? QStringLiteral("NVIDIA")
            : entry.identity.vendorId == QLatin1String("0x1002") ? QStringLiteral("AMD")
            : intel                                              ? QStringLiteral("Intel")
                                                                 : QStringLiteral("GPU");
        cards_->append(entry);
    }
}

GpuBudget ResourceBudgetSampler::readGpu(const Card& card, bool wake) {
    GpuBudget gpu = card.identity;
    const QString& device = card.devicePath;
    gpu.asleep =
        readSmall(device + QStringLiteral("/power/runtime_status")).trimmed() == "suspended";

    if (gpu.vendorId == QLatin1String("0x10de")) {
        if ((!gpu.asleep || wake) && nvidia_) {
            if (auto reading = nvidia_->read(gpu.pciAddress)) {
                nvidiaCache_.insert(gpu.pciAddress, *reading);
                gpu.asleep = false;
            }
        }
        if (nvidiaCache_.contains(gpu.pciAddress)) {
            const auto& reading = nvidiaCache_.value(gpu.pciAddress);
            if (!reading.name.isEmpty())
                gpu.name = reading.name;
            gpu.vramTotalBytes = reading.vramTotalBytes;
            if (!gpu.asleep) {
                gpu.busyPercent = reading.busyPercent;
                gpu.vramUsedBytes = reading.vramUsedBytes;
                gpu.temperatureC = reading.temperatureC;
            }
        }
        if (gpu.asleep)
            gpu.busyPercent = 0.0;
        return gpu;
    }

    if (gpu.asleep) {
        gpu.busyPercent = 0.0;
        gpu.vramTotalBytes = readInteger(device + QStringLiteral("/mem_info_vram_total"));
        return gpu;
    }
    if (!gpu.sharedMemory) {
        gpu.vramTotalBytes = readInteger(device + QStringLiteral("/mem_info_vram_total"));
        gpu.vramUsedBytes = readInteger(device + QStringLiteral("/mem_info_vram_used"));
    }
    if (const auto busy = readInteger(device + QStringLiteral("/gpu_busy_percent")))
        gpu.busyPercent = double(*busy);
    const QString sensors = device + QStringLiteral("/hwmon");
    for (const QString& entry : subdirectories(sensors)) {
        if (const auto milli =
                readInteger(sensors + QLatin1Char('/') + entry + QStringLiteral("/temp1_input"))) {
            gpu.temperatureC = double(*milli) / 1000.0;
            break;
        }
    }
    return gpu;
}

ResourceBudget ResourceBudgetSampler::sample() {
    const std::lock_guard lock(mutex_);
    if (last_ && sinceSample_.isValid() && sinceSample_.elapsed() < minimumIntervalMs_)
        return *last_;
    return measure(false);
}

ResourceBudget ResourceBudgetSampler::sampleForLaunch() {
    const std::lock_guard lock(mutex_);
    return measure(true);
}

ResourceBudget ResourceBudgetSampler::measure(bool wake) {
    ResourceBudget result;

    if (const auto now =
            budget::parseProcStat(readSmall(roots_.procRoot + QStringLiteral("/stat")))) {
        if (lastCpu_ && sinceCpu_.isValid() && sinceCpu_.elapsed() <= kCpuReadingMaxAgeMs)
            result.cpuPercent = budget::cpuPercent(*lastCpu_, *now);
        // Keep the previous share when the two readings are too close to differ.
        if (!result.cpuPercent && last_ && sinceCpu_.isValid() &&
            sinceCpu_.elapsed() <= kCpuReadingMaxAgeMs)
            result.cpuPercent = last_->cpuPercent;
        lastCpu_ = now;
        sinceCpu_.start();
    }
    result.cpuTemperatureC = budget::cpuTemperature(roots_.sysRoot);

    if (const auto memory =
            budget::parseMemInfo(readSmall(roots_.procRoot + QStringLiteral("/meminfo")))) {
        result.ramTotalBytes = memory->totalBytes;
        result.ramAvailableBytes = memory->availableBytes;
    }

    const auto power = budget::powerState(roots_.sysRoot);
    result.batteryPresent = power.batteryPresent;
    result.onBattery = power.onBattery;
    result.batteryPercent = power.batteryPercent;

    const QStorageInfo storage(roots_.diskPath);
    if (storage.isValid() && storage.bytesTotal() > 0) {
        result.diskTotalBytes = storage.bytesTotal();
        result.diskAvailableBytes = storage.bytesAvailable();
    }

    if (!cards_)
        enumerateGpus();
    for (const Card& card : *cards_)
        result.gpus.append(readGpu(card, wake));

    last_ = result;
    sinceSample_.start();
    return result;
}

} // namespace sentinel::core
