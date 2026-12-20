// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/desktop/SystemResourceSampler.h"

#include <QDir>
#include <QFile>
#include <QLibrary>
#include <QStorageInfo>
#include <algorithm>

namespace sentinel::desktop {

namespace resources {
namespace {

constexpr double kGib = 1024.0 * 1024.0 * 1024.0;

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

} // namespace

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
        const int last = std::min<int>(fields.size(), 9);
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
    const QDir hwmon(sysRoot + QStringLiteral("/class/hwmon"));
    for (const QString& entry : hwmon.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::System)) {
        const QString dir = hwmon.filePath(entry);
        const QString name = QString::fromLatin1(readSmall(dir + QStringLiteral("/name")).trimmed());
        if (name != QLatin1String("k10temp") && name != QLatin1String("coretemp"))
            continue;
        // Prefer the package sensor (Tctl on AMD, "Package id 0" on Intel), else temp1.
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

std::optional<GpuReading> amdGpu(const QString& sysRoot) {
    const QDir drm(sysRoot + QStringLiteral("/class/drm"));
    std::optional<GpuReading> best;
    for (const QString& card : drm.entryList({QStringLiteral("card*")}, QDir::Dirs | QDir::System)) {
        if (card.contains(QLatin1Char('-')))
            continue; // connectors such as card1-eDP-1
        const QString device = drm.filePath(card) + QStringLiteral("/device");
        if (readSmall(device + QStringLiteral("/vendor")).trimmed() != "0x1002")
            continue;
        GpuReading gpu;
        gpu.name = QStringLiteral("AMD");
        gpu.vramTotalBytes = readInteger(device + QStringLiteral("/mem_info_vram_total"));
        gpu.vramUsedBytes = readInteger(device + QStringLiteral("/mem_info_vram_used"));
        if (const auto busy = readInteger(device + QStringLiteral("/gpu_busy_percent")))
            gpu.percent = double(*busy);
        const QDir sensors(device + QStringLiteral("/hwmon"));
        for (const QString& entry : sensors.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            if (const auto milli = readInteger(sensors.filePath(entry) + QStringLiteral("/temp1_input"))) {
                gpu.temperatureC = double(*milli) / 1000.0;
                break;
            }
        }
        if (!best || gpu.vramTotalBytes.value_or(0) > best->vramTotalBytes.value_or(0))
            best = gpu;
    }
    return best;
}

namespace {
// Display functions of NVIDIA cards; the audio function of the same card is left out.
QStringList nvidiaDisplayDevices(const QString& sysRoot) {
    const QDir pci(sysRoot + QStringLiteral("/bus/pci/devices"));
    QStringList devices;
    for (const QString& entry : pci.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::System)) {
        const QString dir = pci.filePath(entry);
        if (readSmall(dir + QStringLiteral("/vendor")).trimmed() == "0x10de" &&
            readSmall(dir + QStringLiteral("/class")).trimmed().startsWith("0x03"))
            devices.append(dir);
    }
    return devices;
}
} // namespace

bool nvidiaGpuPresent(const QString& sysRoot) {
    return !nvidiaDisplayDevices(sysRoot).isEmpty();
}

bool nvidiaGpuAsleep(const QString& sysRoot) {
    const QStringList devices = nvidiaDisplayDevices(sysRoot);
    for (const QString& dir : devices) {
        if (readSmall(dir + QStringLiteral("/power/runtime_status")).trimmed() != "suspended")
            return false;
    }
    return !devices.isEmpty();
}

} // namespace resources

// NVML, loaded at run time so Sentinel neither links to nor requires the NVIDIA driver.
struct SystemResourceSampler::Nvml {
    using Device = void*;
    struct Utilization { unsigned int gpu; unsigned int memory; };
    struct Memory { unsigned long long total; unsigned long long free; unsigned long long used; };

    QLibrary library;
    int (*init)() = nullptr;
    int (*shutdown)() = nullptr;
    int (*count)(unsigned int*) = nullptr;
    int (*handle)(unsigned int, Device*) = nullptr;
    int (*name)(Device, char*, unsigned int) = nullptr;
    int (*utilization)(Device, Utilization*) = nullptr;
    int (*memory)(Device, Memory*) = nullptr;
    int (*temperature)(Device, int, unsigned int*) = nullptr;

    bool load() {
        library.setFileNameAndVersion(QStringLiteral("nvidia-ml"), 1);
        if (!library.load())
            return false;
        init = reinterpret_cast<decltype(init)>(library.resolve("nvmlInit_v2"));
        shutdown = reinterpret_cast<decltype(shutdown)>(library.resolve("nvmlShutdown"));
        count = reinterpret_cast<decltype(count)>(library.resolve("nvmlDeviceGetCount_v2"));
        handle = reinterpret_cast<decltype(handle)>(library.resolve("nvmlDeviceGetHandleByIndex_v2"));
        name = reinterpret_cast<decltype(name)>(library.resolve("nvmlDeviceGetName"));
        utilization = reinterpret_cast<decltype(utilization)>(library.resolve("nvmlDeviceGetUtilizationRates"));
        memory = reinterpret_cast<decltype(memory)>(library.resolve("nvmlDeviceGetMemoryInfo"));
        temperature = reinterpret_cast<decltype(temperature)>(library.resolve("nvmlDeviceGetTemperature"));
        if (!init || !shutdown || !count || !handle || !name || !utilization || !memory || !temperature)
            return false;
        return init() == 0;
    }
    ~Nvml() {
        if (shutdown && library.isLoaded())
            shutdown();
    }
};

SystemResourceSampler::SystemResourceSampler(QObject* parent, QString sysRoot, QString procRoot)
    : QObject(parent), m_sysRoot(std::move(sysRoot)), m_procRoot(std::move(procRoot)) {
    m_timer.setInterval(2000);
    connect(&m_timer, &QTimer::timeout, this, &SystemResourceSampler::sampleNow);
}

SystemResourceSampler::~SystemResourceSampler() = default;

void SystemResourceSampler::setActive(bool active) {
    if (active == m_timer.isActive())
        return;
    if (active) {
        m_timer.start();
        sampleNow();
    } else {
        m_timer.stop();
        // A later reading must not compare against a reading from minutes ago.
        m_lastCpu.reset();
    }
    emit activeChanged();
}

std::optional<resources::GpuReading> SystemResourceSampler::nvidiaGpu() {
    if (!m_nvidiaPresent)
        m_nvidiaPresent = resources::nvidiaGpuPresent(m_sysRoot);
    if (!*m_nvidiaPresent)
        return std::nullopt;
    // A powered-down laptop GPU stays down: NVML would wake it just to report idle.
    if (resources::nvidiaGpuAsleep(m_sysRoot)) {
        resources::GpuReading gpu;
        gpu.name = m_nvidiaName;
        gpu.asleep = true;
        gpu.percent = 0.0;
        return gpu;
    }
    if (!m_nvmlTried) {
        m_nvmlTried = true;
        auto nvml = std::make_unique<Nvml>();
        if (nvml->load())
            m_nvml = std::move(nvml);
    }
    if (!m_nvml)
        return std::nullopt;
    unsigned int devices = 0;
    Nvml::Device device = nullptr;
    if (m_nvml->count(&devices) != 0 || devices == 0 || m_nvml->handle(0, &device) != 0)
        return std::nullopt;
    resources::GpuReading gpu;
    char name[96] = {};
    if (m_nvml->name(device, name, sizeof(name)) == 0)
        m_nvidiaName = QString::fromUtf8(name).remove(QStringLiteral("NVIDIA ")).trimmed();
    gpu.name = m_nvidiaName;
    Nvml::Utilization utilization{};
    if (m_nvml->utilization(device, &utilization) == 0)
        gpu.percent = double(utilization.gpu);
    Nvml::Memory memory{};
    if (m_nvml->memory(device, &memory) == 0) {
        gpu.vramUsedBytes = qint64(memory.used);
        gpu.vramTotalBytes = qint64(memory.total);
    }
    unsigned int celsius = 0;
    if (m_nvml->temperature(device, 0 /* NVML_TEMPERATURE_GPU */, &celsius) == 0)
        gpu.temperatureC = double(celsius);
    return gpu;
}

void SystemResourceSampler::sampleNow() {
    using namespace resources;
    QVariantMap next;

    QFile stat(m_procRoot + QStringLiteral("/stat"));
    if (stat.open(QIODevice::ReadOnly)) {
        if (const auto now = parseProcStat(stat.readAll())) {
            if (m_lastCpu) {
                if (const auto percent = cpuPercent(*m_lastCpu, *now))
                    next.insert(QStringLiteral("cpuPercent"), *percent);
            }
            m_lastCpu = now;
        }
    }
    // Keep the previous processor share until a second reading gives a fresh one.
    if (!next.contains(QStringLiteral("cpuPercent")) && m_metrics.contains(QStringLiteral("cpuPercent")))
        next.insert(QStringLiteral("cpuPercent"), m_metrics.value(QStringLiteral("cpuPercent")));

    QFile meminfo(m_procRoot + QStringLiteral("/meminfo"));
    if (meminfo.open(QIODevice::ReadOnly)) {
        if (const auto memory = parseMemInfo(meminfo.readAll())) {
            next.insert(QStringLiteral("ramTotalGb"), double(memory->totalBytes) / kGib);
            next.insert(QStringLiteral("ramUsedGb"),
                        double(memory->totalBytes - memory->availableBytes) / kGib);
        }
    }

    const QStorageInfo home(QDir::homePath());
    if (home.isValid() && home.bytesTotal() > 0) {
        next.insert(QStringLiteral("diskTotalGb"), double(home.bytesTotal()) / kGib);
        next.insert(QStringLiteral("diskUsedGb"), double(home.bytesTotal() - home.bytesAvailable()) / kGib);
    }

    if (const auto celsius = cpuTemperature(m_sysRoot))
        next.insert(QStringLiteral("cpuTemperatureC"), *celsius);

    std::optional<GpuReading> gpu = nvidiaGpu();
    if (!gpu)
        gpu = amdGpu(m_sysRoot);
    if (gpu) {
        if (!gpu->name.isEmpty())
            next.insert(QStringLiteral("gpuName"), gpu->name);
        next.insert(QStringLiteral("gpuAsleep"), gpu->asleep);
        if (gpu->percent)
            next.insert(QStringLiteral("gpuPercent"), *gpu->percent);
        if (gpu->vramUsedBytes)
            next.insert(QStringLiteral("vramUsedGb"), double(*gpu->vramUsedBytes) / kGib);
        if (gpu->vramTotalBytes)
            next.insert(QStringLiteral("vramTotalGb"), double(*gpu->vramTotalBytes) / kGib);
        if (gpu->temperatureC)
            next.insert(QStringLiteral("gpuTemperatureC"), *gpu->temperatureC);
    }

    if (next != m_metrics) {
        m_metrics = next;
        emit metricsChanged();
    }
}

} // namespace sentinel::desktop
