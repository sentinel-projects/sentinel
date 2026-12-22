// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/runtime/ProcessSandbox.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QStandardPaths>
#if defined(Q_OS_LINUX)
#include <link.h>
#endif
#if defined(Q_OS_MACOS)
#include <mach-o/dyld.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#endif
#if defined(Q_OS_WIN)
#include "WindowsProcessSandbox.h"
#endif

namespace sentinel::core {

namespace {

// Only the macOS Seatbelt profile builder emits literals; GCC warns elsewhere.
[[maybe_unused]] QString profileLiteral(QString path) {
    path.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    path.replace(QLatin1Char('"'), QStringLiteral("\\\""));
    return QStringLiteral("\"") + path + QStringLiteral("\"");
}

#if defined(Q_OS_MACOS)
QStringList machODependencies(const QString& path) {
    QStringList dylibs;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return dylibs;

    uint32_t magic = 0;
    if (file.read(reinterpret_cast<char*>(&magic), sizeof(magic)) != sizeof(magic))
        return dylibs;

    qint64 headerOffset = 0;
    if (magic == FAT_MAGIC || magic == FAT_CIGAM || magic == FAT_MAGIC_64 ||
        magic == FAT_CIGAM_64) {
        const bool swap = (magic == FAT_CIGAM || magic == FAT_CIGAM_64);
        const bool is64 = (magic == FAT_MAGIC_64 || magic == FAT_CIGAM_64);
        uint32_t nfat_arch = 0;
        if (file.read(reinterpret_cast<char*>(&nfat_arch), sizeof(nfat_arch)) != sizeof(nfat_arch))
            return dylibs;
        if (swap)
            nfat_arch = __builtin_bswap32(nfat_arch);

        for (uint32_t i = 0; i < nfat_arch; ++i) {
            cpu_type_t cputype = 0;
            uint64_t offset = 0;
            if (is64) {
                fat_arch_64 arch{};
                if (file.read(reinterpret_cast<char*>(&arch), sizeof(arch)) != sizeof(arch))
                    return dylibs;
                cputype = swap ? __builtin_bswap32(arch.cputype) : arch.cputype;
                offset = swap ? __builtin_bswap64(arch.offset) : arch.offset;
            } else {
                fat_arch arch{};
                if (file.read(reinterpret_cast<char*>(&arch), sizeof(arch)) != sizeof(arch))
                    return dylibs;
                cputype = swap ? __builtin_bswap32(arch.cputype) : arch.cputype;
                offset = swap ? __builtin_bswap32(arch.offset) : arch.offset;
            }
#if defined(__arm64__)
            if (cputype == CPU_TYPE_ARM64) {
                headerOffset = static_cast<qint64>(offset);
                break;
            }
#elif defined(__x86_64__)
            if (cputype == CPU_TYPE_X86_64) {
                headerOffset = static_cast<qint64>(offset);
                break;
            }
#endif
            if (headerOffset == 0 && i == 0)
                headerOffset = static_cast<qint64>(offset);
        }
        if (!file.seek(headerOffset))
            return dylibs;
        if (file.read(reinterpret_cast<char*>(&magic), sizeof(magic)) != sizeof(magic))
            return dylibs;
    }

    if (magic == MH_MAGIC_64 || magic == MH_CIGAM_64) {
        const bool swap = (magic == MH_CIGAM_64);
        mach_header_64 header{};
        if (!file.seek(headerOffset))
            return dylibs;
        if (file.read(reinterpret_cast<char*>(&header), sizeof(header)) != sizeof(header))
            return dylibs;
        uint32_t ncmds = swap ? __builtin_bswap32(header.ncmds) : header.ncmds;
        for (uint32_t i = 0; i < ncmds; ++i) {
            const auto cmdOffset = file.pos();
            load_command cmd{};
            if (file.read(reinterpret_cast<char*>(&cmd), sizeof(cmd)) != sizeof(cmd))
                break;
            const uint32_t cmdType = swap ? __builtin_bswap32(cmd.cmd) : cmd.cmd;
            const uint32_t cmdSize = swap ? __builtin_bswap32(cmd.cmdsize) : cmd.cmdsize;
            if (cmdSize < sizeof(load_command))
                break;
            if (cmdType == LC_LOAD_DYLIB || cmdType == LC_LOAD_WEAK_DYLIB ||
                cmdType == LC_REEXPORT_DYLIB) {
                dylib_command dylibCmd{};
                if (file.seek(cmdOffset) && file.read(reinterpret_cast<char*>(&dylibCmd),
                                                      sizeof(dylibCmd)) == sizeof(dylibCmd)) {
                    const uint32_t nameOffset = swap ? __builtin_bswap32(dylibCmd.dylib.name.offset)
                                                     : dylibCmd.dylib.name.offset;
                    if (nameOffset < cmdSize) {
                        const auto nameLen = cmdSize - nameOffset;
                        if (file.seek(cmdOffset + nameOffset)) {
                            const QByteArray nameBytes = file.read(nameLen);
                            const auto name = QString::fromUtf8(nameBytes.constData());
                            if (!name.isEmpty())
                                dylibs.append(name);
                        }
                    }
                }
            }
            if (!file.seek(cmdOffset + cmdSize))
                break;
        }
    }
    return dylibs;
}
#endif

QProcessEnvironment restrictedEnvironment(const QProcessEnvironment& source,
                                          const SandboxExecutionPlan& plan) {
    const auto isolateGit = [&plan](QProcessEnvironment result) {
        if (plan.isolateGitConfiguration) {
            for (const auto& key : result.keys())
                if (key.startsWith(QStringLiteral("GIT_")))
                    result.remove(key);
            result.insert(QStringLiteral("GIT_CONFIG_NOSYSTEM"), QStringLiteral("1"));
#if defined(Q_OS_WIN)
            result.insert(QStringLiteral("GIT_CONFIG_GLOBAL"), QStringLiteral("NUL"));
#else
            result.insert(QStringLiteral("GIT_CONFIG_GLOBAL"), QStringLiteral("/dev/null"));
#endif
            result.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
            result.insert(QStringLiteral("GIT_OPTIONAL_LOCKS"), QStringLiteral("0"));
        }
        return result;
    };
    if (!plan.restrictedEnvironment)
        return isolateGit(source);
    QProcessEnvironment result;
    for (const auto& key : {"PATH", "LANG", "LC_ALL", "LC_CTYPE", "TERM", "TMPDIR", "TMP", "TEMP"}) {
        const auto name = QString::fromLatin1(key);
        if (source.contains(name)) result.insert(name, source.value(name));
    }
#if defined(Q_OS_WIN)
    for (const auto& key : {"SystemRoot", "WINDIR"}) {
        const auto name = QString::fromLatin1(key);
        if (source.contains(name)) result.insert(name, source.value(name));
    }
#endif
    if (!plan.temporaryDirectory.isEmpty()) {
        result.insert(QStringLiteral("TMPDIR"), plan.temporaryDirectory);
        result.insert(QStringLiteral("TMP"), plan.temporaryDirectory);
        result.insert(QStringLiteral("TEMP"), plan.temporaryDirectory);
    }
    return isolateGit(result);
}

} // namespace

PlatformProcessSandbox::PlatformProcessSandbox() {
#if defined(Q_OS_MACOS)
    static const QString launcher = QStandardPaths::findExecutable(QStringLiteral("sandbox-exec"));
    launcher_ = launcher;
#elif defined(Q_OS_LINUX)
    static const QString launcher = QStandardPaths::findExecutable(QStringLiteral("bwrap"));
    launcher_ = launcher;
#endif
}

SandboxLaunch PlatformProcessSandbox::prepare(const SandboxExecutionPlan& plan,
                                              const QString& program,
                                              const QStringList& arguments,
                                              const QProcessEnvironment& environment) const {
    SandboxLaunch launch;
    launch.environment = restrictedEnvironment(environment, plan);
    launch.result.backend =
#if defined(Q_OS_MACOS)
        QStringLiteral("macOS sandbox-exec");
#elif defined(Q_OS_LINUX)
        QStringLiteral("Linux bubblewrap");
#else
        QStringLiteral("Windows restricted process");
#endif
#if !defined(Q_OS_WIN)
    if (launcher_.isEmpty()) {
        launch.result.failureCategory = QStringLiteral("BackendUnavailable");
        return launch;
    }
#endif
    const QFileInfo workdir(plan.workingDirectory);
    if (!workdir.exists() || !workdir.isDir() || workdir.canonicalFilePath().isEmpty()) {
        launch.result.enforcement = SandboxEnforcement::Failed;
        launch.result.failureCategory = QStringLiteral("InvalidWorkingDirectory");
        return launch;
    }
    const auto canonicalWorkdir = workdir.canonicalFilePath();
    const auto home = QFileInfo(QDir::homePath()).canonicalFilePath();
    const auto pathCase =
#if defined(Q_OS_WIN)
        Qt::CaseInsensitive;
#else
        Qt::CaseSensitive;
#endif
    if (QDir(canonicalWorkdir).isRoot() ||
        (!home.isEmpty() &&
         (canonicalWorkdir.compare(home, pathCase) == 0 ||
          home.startsWith(canonicalWorkdir + QLatin1Char('/'), pathCase)))) {
        launch.result.enforcement = SandboxEnforcement::Failed;
        launch.result.failureCategory = QStringLiteral("WorkingDirectoryTooBroad");
        return launch;
    }
    if (!QFileInfo(program).isAbsolute() || !QFileInfo(program).isExecutable()) {
        launch.result.enforcement = SandboxEnforcement::Failed;
        launch.result.failureCategory = QStringLiteral("ExecutableUnavailable");
        return launch;
    }
    for (const auto& path : plan.readablePaths + plan.writablePaths) {
        if (!QFileInfo(path).isAbsolute()) {
            launch.result.enforcement = SandboxEnforcement::Failed;
            launch.result.failureCategory = QStringLiteral("InvalidAuthorizedPath");
            return launch;
        }
    }
    const auto temporaryRoot = QFileInfo(QDir::tempPath()).canonicalFilePath();
    const auto temporaryPath = QFileInfo(plan.temporaryDirectory).canonicalFilePath();
    if (temporaryRoot.isEmpty() || temporaryPath.isEmpty() ||
        !temporaryPath.startsWith(temporaryRoot + QLatin1Char('/'), pathCase)) {
        launch.result.enforcement = SandboxEnforcement::Failed;
        launch.result.failureCategory = QStringLiteral("InvalidTemporaryDirectory");
        return launch;
    }
#if defined(Q_OS_WIN)
    launch.program = program;
    launch.arguments = arguments;
    launch.result.environmentRestricted = plan.restrictedEnvironment;
    auto native = std::make_shared<WindowsSandboxState>();
    HANDLE currentToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY |
                                                 TOKEN_ASSIGN_PRIMARY, &currentToken)) {
        launch.result.enforcement = SandboxEnforcement::Failed;
        launch.result.failureCategory = QStringLiteral("TokenUnavailable");
        return launch;
    }
    BYTE administratorsSid[SECURITY_MAX_SID_SIZE];
    DWORD sidBytes = sizeof(administratorsSid);
    if (!CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, administratorsSid,
                            &sidBytes)) {
        CloseHandle(currentToken);
        launch.result.enforcement = SandboxEnforcement::Failed;
        launch.result.failureCategory = QStringLiteral("AdministratorsSidUnavailable");
        return launch;
    }
    SID_AND_ATTRIBUTES disabledAdmin{administratorsSid, 0};
    const BOOL restricted = CreateRestrictedToken(currentToken, DISABLE_MAX_PRIVILEGE,
                                                  1, &disabledAdmin, 0, nullptr, 0, nullptr,
                                                  &native->token);
    CloseHandle(currentToken);
    if (!restricted) {
        launch.result.enforcement = SandboxEnforcement::Failed;
        launch.result.failureCategory = QStringLiteral("RestrictedTokenUnavailable");
        return launch;
    }
    launch.result.restrictedToken = true;
    native->job = CreateJobObjectW(nullptr, nullptr);
    if (!native->job) {
        launch.result.enforcement = SandboxEnforcement::Failed;
        launch.result.failureCategory = QStringLiteral("JobUnavailable");
        return launch;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(native->job, JobObjectExtendedLimitInformation,
                                 &limits, sizeof(limits))) {
        launch.result.enforcement = SandboxEnforcement::Failed;
        launch.result.failureCategory = QStringLiteral("JobConfigurationFailed");
        return launch;
    }
    launch.result.processTreeControlled = true;
    launch.result.filesystemRestricted = false;
    launch.result.networkDenied = false;
    launch.result.enforcement = SandboxEnforcement::PartiallyEnforced;
    launch.result.failureCategory = !plan.networkAllowed
        ? QStringLiteral("NetworkDenialUnavailable")
        : QStringLiteral("FilesystemConfinementUnavailable");
    if (plan.requireEnforcement) return launch;
    launch.windows = std::move(native);
    launch.permitted = true;
    return launch;
#elif defined(Q_OS_MACOS)
    // system.sb provides the macOS runtime baseline needed for a child to
    // start (including its inherited stdio descriptors).  Without it even a
    // simple stdio process aborts before exec, which makes the MCP transport
    // fail during its initialize handshake.
    QString profile = QStringLiteral("(version 1)(deny default)(import \"system.sb\")"
                                     "(allow process-exec)(allow process-fork)"
                                     "(allow signal (target self))"
                                     "(allow file-read* (subpath \"/System\")"
                                     "(subpath \"/usr\") (subpath \"/bin\")"
                                     "(subpath \"/sbin\") (subpath \"/Library\")"
                                     "(literal \"/dev/null\"))");
    // This backend has no kill-on-close process-tree primitive. For a host which
    // forbids detached children, enforce the stronger invariant: no children
    // can be created at all. Brokered processes are launched by the desktop,
    // never by plugin code. Deny overrides the runtime baseline's fork allow.
    if (plan.forbidDetachedChildren)
        profile += QStringLiteral("(deny process-fork)");
    profile += QStringLiteral("(allow file-read* (literal %1))").arg(profileLiteral(program));
    // Homebrew is the supported Qt distribution on macOS.  A Qt-based local
    // MCP server can load its framework dependencies from this immutable
    // prefix; denying it makes the child exit before the stdio handshake.
    for (const auto* prefix : {"/opt/homebrew/opt/qtbase", "/usr/local/opt/qtbase"}) {
        const QString homebrewQtAlias = QString::fromLatin1(prefix);
        const QString homebrewQtBase = QFileInfo(homebrewQtAlias).canonicalFilePath();
        if (!homebrewQtBase.isEmpty()) {
            profile += QStringLiteral("(allow file-read* file-map-executable (subpath %1))")
                           .arg(profileLiteral(homebrewQtBase));
            // dyld also inspects the install-name alias before resolving the Cellar
            // target. Both names refer to the same read-only runtime dependency.
            profile += QStringLiteral("(allow file-read* file-map-executable (subpath %1))")
                           .arg(profileLiteral(homebrewQtAlias));
        }
    }
    // Newer macOS /bin/sh reads this system-owned selector before exec.
    profile += QStringLiteral("(allow file-read* (literal \"/private/var/select/sh\"))"
                              "(allow file-read-metadata (literal \"/private/var/select\"))");
    // Coding subprocesses need their installed runtime, not access to arbitrary
    // package-manager configuration or the user's home. Resolve a closed set of
    // toolchain commands and authorize only their immutable Cellar version roots
    // and their linked shared libraries.
    QSet<QString> runtimeImages;
    const auto authorizeAncestors = [&](const QString& path) {
        auto directory = QFileInfo(path).absolutePath();
        while (!QDir(directory).isRoot()) {
            profile += QStringLiteral("(allow file-read-metadata (literal %1))")
                           .arg(profileLiteral(directory));
            directory = QFileInfo(directory).absolutePath();
        }
    };
    const auto authorizeCellarPackage = [&](const QString& canonical) {
        QString package;
        for (const auto* prefix : {"/opt/homebrew/Cellar/", "/usr/local/Cellar/"}) {
            const auto cellar = QString::fromLatin1(prefix);
            if (!canonical.startsWith(cellar))
                continue;
            const auto parts = canonical.mid(cellar.size()).split(QLatin1Char('/'));
            if (parts.size() >= 2)
                package = cellar + parts.at(0) + QLatin1Char('/') + parts.at(1);
        }
        if (!package.isEmpty()) {
            profile += QStringLiteral("(allow file-read* file-map-executable (subpath %1))")
                           .arg(profileLiteral(package));
        }
        return package;
    };
    QStringList toolchain;
    for (const auto* command : {"python3", "node", "cmake", "ninja", "git", "clang", "clang++"})
        toolchain.append(QStandardPaths::findExecutable(QString::fromLatin1(command)));
    // The launched program itself may come from Homebrew too (whisper-cli, piper): without
    // its own Cellar package and linked libraries, dyld aborts the child before main.
    toolchain.append(program);
    for (const auto& executable : toolchain) {
        const auto canonical = QFileInfo(executable).canonicalFilePath();
        const auto package = authorizeCellarPackage(canonical);
        if (package.isEmpty())
            continue;
        profile += QStringLiteral("(allow file-read* file-map-executable (literal %1))")
                       .arg(profileLiteral(executable));
        for (const auto& path : {executable, canonical})
            authorizeAncestors(path);

        // Dynamically inspect toolchain executable load commands to discover
        // dependent dylibs installed under Homebrew (such as pcre2 or gettext for git).
        const auto deps = machODependencies(canonical);
        for (const auto& dep : deps) {
            if (dep.startsWith(QStringLiteral("/opt/homebrew/")) ||
                dep.startsWith(QStringLiteral("/usr/local/Cellar/")) ||
                dep.startsWith(QStringLiteral("/usr/local/opt/"))) {
                runtimeImages.insert(dep);
                const auto depCanonical = QFileInfo(dep).canonicalFilePath();
                if (!depCanonical.isEmpty()) {
                    runtimeImages.insert(depCanonical);
                    authorizeCellarPackage(depCanonical);
                    authorizeAncestors(depCanonical);
                }
                authorizeAncestors(dep);
            }
        }
    }
    // Defense-in-depth: authorize explicit immutable Cellar package roots for common
    // toolchain shared libraries if present on the host.
    for (const auto* pkg : {"pcre2", "gettext", "libunistring", "json-c"}) {
        for (const auto* prefix : {"/opt/homebrew/opt/", "/usr/local/opt/"}) {
            const auto optPath = QString::fromLatin1(prefix) + QString::fromLatin1(pkg);
            const auto canonicalPath = QFileInfo(optPath).canonicalFilePath();
            if (!canonicalPath.isEmpty()) {
                runtimeImages.insert(optPath);
                runtimeImages.insert(canonicalPath);
                authorizeCellarPackage(canonicalPath);
                profile += QStringLiteral("(allow file-read* file-map-executable (subpath %1))")
                               .arg(profileLiteral(optPath));
                authorizeAncestors(optPath);
                authorizeAncestors(canonicalPath);
            }
        }
    }
    // Apple SDKs and command-line tools are system runtime assets. User project
    // files, keychains and provisioning profiles under home remain outside scope.
    for (const auto& sdk : {QStringLiteral("/Applications/Xcode.app/Contents/Developer"),
                            QStringLiteral("/Library/Developer/CommandLineTools")}) {
        const auto canonical = QFileInfo(sdk).canonicalFilePath();
        if (!canonical.isEmpty())
            profile += QStringLiteral("(allow file-read* file-map-executable (subpath %1))")
                           .arg(profileLiteral(canonical));
    }
    // Permit library directories of already-loaded Homebrew runtime images
    // (for example Qt's ICU dependency), not the entire package-manager tree. dyld may check
    // both an install-name symlink and its canonical target.
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const auto* imageName = _dyld_get_image_name(i);
        if (!imageName)
            continue;
        const QString image = QString::fromUtf8(imageName);
        const bool isHomebrew = image.startsWith(QStringLiteral("/opt/homebrew/")) ||
                                image.startsWith(QStringLiteral("/usr/local/Cellar/")) ||
                                image.startsWith(QStringLiteral("/usr/local/opt/"));
        if (!isHomebrew) {
            // Hosted CI and official Qt installers put frameworks outside
            // Homebrew. Authorize only libraries already loaded by this trusted
            // parent, never their installation prefix or a user's home tree.
            const auto framework = image.indexOf(QStringLiteral(".framework/"));
            if (framework < 0 && !image.endsWith(QStringLiteral(".dylib"))) {
                continue;
            }
            if (image.startsWith(QStringLiteral("/System/")) ||
                image.startsWith(QStringLiteral("/usr/"))) {
                continue; // Covered by the runtime baseline above.
            }
            const auto runtime = framework >= 0
                                     ? image.left(framework + QStringLiteral(".framework").size())
                                     : image;
            profile += QStringLiteral("(allow file-read* file-map-executable (subpath %1))")
                           .arg(profileLiteral(runtime));
            const auto canonicalRuntime = QFileInfo(runtime).canonicalFilePath();
            if (!canonicalRuntime.isEmpty()) {
                profile += QStringLiteral("(allow file-read* file-map-executable (subpath %1))")
                               .arg(profileLiteral(canonicalRuntime));
            }
            for (const auto& path : {runtime, canonicalRuntime}) {
                if (path.isEmpty()) {
                    continue;
                }
                authorizeAncestors(path);
            }
            continue;
        }
        runtimeImages.insert(image);
        const auto canonical = QFileInfo(image).canonicalFilePath();
        if (!canonical.isEmpty())
            runtimeImages.insert(canonical);
    }
    for (const auto& image : runtimeImages) {
        const auto canonical = QFileInfo(image).canonicalFilePath();
        for (const auto* prefix : {"/opt/homebrew/Cellar/", "/usr/local/Cellar/"}) {
            const auto cellar = QString::fromLatin1(prefix);
            if (!canonical.startsWith(cellar))
                continue;
            const auto parts = canonical.mid(cellar.size()).split(QLatin1Char('/'));
            if (parts.size() > 2) {
                const auto prefixStr = QString::fromLatin1(prefix);
                const auto optPrefix = prefixStr.left(prefixStr.indexOf(QLatin1String("Cellar/"))) +
                                       QLatin1String("opt/");
                const QString alias = optPrefix + parts.first() + QLatin1Char('/') +
                                      parts.mid(2).join(QLatin1Char('/'));
                if (QFileInfo(alias).canonicalFilePath() == canonical)
                    runtimeImages.insert(alias);
                // ABI install names can be additional symlinks (78 -> 78.3).
                const QDir aliases(QFileInfo(alias).absolutePath());
                for (const auto& candidate : aliases.entryInfoList(QDir::Files))
                    if (candidate.canonicalFilePath() == canonical)
                        runtimeImages.insert(candidate.absoluteFilePath());
            }
        }
    }
    QSet<QString> runtimeDirectories;
    for (const auto& image : runtimeImages) {
        profile += QStringLiteral("(allow file-read* file-map-executable (subpath %1))")
                       .arg(profileLiteral(QFileInfo(image).absolutePath()));
        profile += QStringLiteral("(allow file-read* file-map-executable (literal %1))")
                       .arg(profileLiteral(image));
        QString directory = QFileInfo(image).absolutePath();
        while (directory.startsWith(QStringLiteral("/opt/homebrew/"))) {
            runtimeDirectories.insert(directory);
            directory = QFileInfo(directory).absolutePath();
        }
    }
    for (const auto& directory : runtimeDirectories)
        profile += QStringLiteral("(allow file-read-metadata (literal %1))")
                       .arg(profileLiteral(directory));
    // Qt canonicalizes an absolute plugin path before loading it. Permit only
    // metadata traversal of ancestors; their contents remain inaccessible.
    for (const auto& path : plan.readablePaths + plan.writablePaths + QStringList{program}) {
        auto directory = QFileInfo(path).absolutePath();
        while (!QDir(directory).isRoot()) {
            profile += QStringLiteral("(allow file-read-metadata (literal %1))")
                           .arg(profileLiteral(directory));
            directory = QFileInfo(directory).absolutePath();
        }
    }
    for (const auto& path : plan.readablePaths)
        profile += QStringLiteral("(allow file-read* (subpath %1))").arg(profileLiteral(path));
    for (const auto& path : plan.writablePaths)
        profile += QStringLiteral("(allow file-read* file-write* (subpath %1))")
                       .arg(profileLiteral(path));
    if (!plan.temporaryDirectory.isEmpty())
        profile += QStringLiteral("(allow file-read* file-write* (subpath %1))")
                       .arg(profileLiteral(plan.temporaryDirectory));
    if (plan.networkAllowed)
        profile += QStringLiteral("(allow network*)");
    launch.program = launcher_;
    launch.arguments = {QStringLiteral("-p"), profile, program};
    launch.arguments.append(arguments);
    launch.result.processTreeControlled = plan.forbidDetachedChildren;
#elif defined(Q_OS_LINUX)
    launch.program = launcher_;
    launch.arguments = {QStringLiteral("--die-with-parent"), QStringLiteral("--unshare-user"),
                        QStringLiteral("--unshare-pid"), QStringLiteral("--unshare-ipc"),
                        QStringLiteral("--proc"), QStringLiteral("/proc"),
                        QStringLiteral("--dev"), QStringLiteral("/dev")};
    if (!plan.networkAllowed) launch.arguments.append(QStringLiteral("--unshare-net"));
    QSet<QString> created;
    const auto prepareParents = [&](const QString& path) {
        QString parent = QFileInfo(path).absolutePath();
        QStringList missing;
        while (parent != QLatin1String("/") && !created.contains(parent)) {
            missing.prepend(parent);
            parent = QFileInfo(parent).absolutePath();
        }
        for (const auto& item : missing) {
            launch.arguments.append({QStringLiteral("--dir"), item});
            created.insert(item);
        }
    };
    for (const auto& path : {"/usr", "/bin", "/sbin", "/lib", "/lib64"}) {
        const QFileInfo systemPath(QString::fromLatin1(path));
        if (!systemPath.exists()) continue;
        if (systemPath.isSymLink())
            launch.arguments.append({QStringLiteral("--symlink"), systemPath.symLinkTarget(),
                                     QString::fromLatin1(path)});
        else
            launch.arguments.append({QStringLiteral("--ro-bind"), QString::fromLatin1(path),
                                     QString::fromLatin1(path)});
    }
    for (const auto& path : {"/etc/ld.so.cache", "/etc/nsswitch.conf", "/etc/passwd",
                             "/etc/group"}) {
        if (QFileInfo::exists(QString::fromLatin1(path))) {
            prepareParents(QString::fromLatin1(path));
            launch.arguments.append({QStringLiteral("--ro-bind"), QString::fromLatin1(path),
                                     QString::fromLatin1(path)});
        }
    }
    // Only expose individual runtime images already loaded into this trusted
    // process. In particular, an SDK Qt installation may live outside /usr.
    // Never bind the SDK directory or forward caller-controlled loader paths.
    QSet<QString> runtimeImages;
    dl_iterate_phdr(
        [](dl_phdr_info* image, size_t, void* context) {
            const QFileInfo file(QString::fromLocal8Bit(image->dlpi_name));
            if (file.isAbsolute() && file.isFile())
                static_cast<QSet<QString>*>(context)->insert(file.absoluteFilePath());
            return 0;
        },
        &runtimeImages);
    auto images = runtimeImages.values();
    images.sort();
    for (const auto& image : images) {
        if (image.startsWith(QLatin1String("/usr/")) || image.startsWith(QLatin1String("/lib/")) ||
            image.startsWith(QLatin1String("/lib64/")))
            continue; // Already covered by the system runtime baseline.
        const auto canonical = QFileInfo(image).canonicalFilePath();
        if (canonical.isEmpty()) {
            launch.result.enforcement = SandboxEnforcement::Failed;
            launch.result.failureCategory = QStringLiteral("RuntimeImageUnavailable");
            return launch;
        }
        // Mount the verified target at both loader and canonical names. All
        // ancestors are empty synthetic directories, not host directory binds.
        for (const auto& name : QSet<QString>{image, canonical}) {
            prepareParents(name);
            launch.arguments.append({QStringLiteral("--ro-bind"), canonical, name});
        }
    }
    if (plan.gpuDeviceAccess) {
        // Only device nodes that exist; their parents come from the sandbox's /dev.
        QStringList devices;
        const QDir dev(QStringLiteral("/dev"));
        for (const auto& name :
             dev.entryList({QStringLiteral("nvidia*")}, QDir::System | QDir::Files))
            devices << dev.filePath(name);
        for (const auto* path : {"/dev/dri", "/dev/kfd"})
            if (QFileInfo::exists(QString::fromLatin1(path)))
                devices << QString::fromLatin1(path);
        for (const auto& device : devices)
            launch.arguments.append({QStringLiteral("--dev-bind"), device, device});
        // GPU runtimes describe the hardware from sysfs before they open a device: CUDA
        // fails with "OS call failed" without /sys/devices and /sys/module, ROCm reads its
        // topology under /sys/class/kfd. Read-only hardware description, no user data.
        bool sysCreated = false;
        for (const auto* path : {"/sys/devices", "/sys/bus", "/sys/class", "/sys/module"}) {
            if (!QFileInfo(QString::fromLatin1(path)).isDir())
                continue;
            if (!sysCreated) {
                launch.arguments.append({QStringLiteral("--dir"), QStringLiteral("/sys")});
                sysCreated = true;
            }
            launch.arguments.append({QStringLiteral("--ro-bind"), QString::fromLatin1(path),
                                     QString::fromLatin1(path)});
        }
    }
    for (const auto& path : plan.readablePaths) {
        prepareParents(path);
        launch.arguments.append({QStringLiteral("--ro-bind"), path, path});
    }
    for (const auto& path : plan.writablePaths) {
        prepareParents(path);
        launch.arguments.append({QStringLiteral("--bind"), path, path});
    }
    if (!plan.temporaryDirectory.isEmpty()) {
        prepareParents(plan.temporaryDirectory);
        launch.arguments.append({QStringLiteral("--bind"), plan.temporaryDirectory,
                                 plan.temporaryDirectory});
    }
    launch.arguments.append({QStringLiteral("--chdir"), workdir.canonicalFilePath(),
                             QStringLiteral("--"), program});
    launch.arguments.append(arguments);
    launch.result.processTreeControlled = true;
#endif
    launch.result.enforcement = SandboxEnforcement::Enforced;
    launch.result.networkDenied = !plan.networkAllowed;
    launch.result.filesystemRestricted = true;
    launch.result.environmentRestricted = plan.restrictedEnvironment;
    launch.permitted = true;
    return launch;
}

QString sandboxEnforcementName(SandboxEnforcement enforcement) {
    switch (enforcement) {
    case SandboxEnforcement::Enforced: return QStringLiteral("Enforced");
    case SandboxEnforcement::PartiallyEnforced: return QStringLiteral("Partially Enforced");
    case SandboxEnforcement::Unsupported: return QStringLiteral("Unsupported");
    case SandboxEnforcement::Failed: return QStringLiteral("Failed");
    }
    return QStringLiteral("Unsupported");
}

} // namespace sentinel::core
