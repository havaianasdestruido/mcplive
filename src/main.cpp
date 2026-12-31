 /*
    SPDX-FileCopyrightText: 2007 Marco Gittler <g.marco@freenet.de>
    SPDX-FileCopyrightText: 2008 Jean-Baptiste Mardelle <jb@kdenlive.org>

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "core.h"
#ifdef CRASH_AUTO_TEST
#include "logger.hpp"
#endif
#include "definitions.h"
#include "dialogs/wizard.h"
#include "kdenlive_debug.h"
#include "kdenlivesettings.h"
// Required for MacOS definition of MLT_LC_NAME
#include "lib/localeHandling.h"
#ifdef BUILD_MCP
#include "mcp/mcpbridge.h"
#include "mcp/mcpheadless.h"
#include "mcp/transport/mcplog.h"
#endif
#include "render/renderrequest.h"
#include "startuptrace.h"
#include <config-kdenlive.h>
#include <project/projectmanager.h>

#include <mlt++/Mlt.h>

 extern "C" {
#include <libavutil/avutil.h>
 }

#include <KAboutData>
#include <KConfigGroup>
#ifdef USE_DRMINGW
#include <exchndl.h>
#elif defined(KF5_USE_CRASH)
#include <KCrash>
#endif

#include <KIconLoader>
#include <KIconTheme>
#include <KNotification>
#include <KSandbox>
#include <KSharedConfig>

#ifndef NODBUS
#include <KDBusService>
#endif

#include <KStyleManager>
#include <kddockwidgets/DockWidget.h>

#include <KLocalizedString>
#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDir>
#include <QFile>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QResource>
#include <QStandardPaths>

#include <QUndoGroup>
#include <QUrl> //new

#include <cstdio>

#ifdef Q_OS_WIN
#include <windows.h>
#if !defined(USE_DRMINGW)
#include <appmodel.h>
#endif
 extern "C" {
 // Inform the driver we could make use of the discrete gpu
 // __declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
 // __declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
 }
static QString getShortPath(const QString &longPath)
{
    std::wstring longPathStd = QDir::toNativeSeparators(longPath).toStdWString();
    DWORD size = GetShortPathNameW(longPathStd.c_str(), nullptr, 0);
    if (size > 0) {
        std::vector<wchar_t> buffer(size);
        if (GetShortPathNameW(longPathStd.c_str(), buffer.data(), size) > 0) {
            return QString::fromWCharArray(buffer.data());
        }
    }
    return longPath;
}
#endif

static KdenlivePackageType getPackageType()
{
#if defined(Q_OS_WIN) && !defined(USE_DRMINGW)
    UINT32 length = 0;
    const LONG result = GetCurrentPackageFullName(&length, nullptr);

    if (result == ERROR_INSUFFICIENT_BUFFER) {
        return KdenlivePackageType::WindowsAppStore;
    }
    return KdenlivePackageType::Unknown;
#else
     QString packageType;
     if (qEnvironmentVariableIsSet("PACKAGE_TYPE")) {
         packageType = qgetenv("PACKAGE_TYPE").toLower();
     }

     if (packageType == QStringLiteral("appimage")) {
         return KdenlivePackageType::AppImage;
     }

     if (packageType == QStringLiteral("flatpak")) {
         return KdenlivePackageType::Flatpak;
     }

     if (packageType == QStringLiteral("snap")) {
         return KdenlivePackageType::Snap;
     }

     if (KSandbox::isFlatpak()) {
         return KdenlivePackageType::Flatpak;
     }

     if (KSandbox::isSnap()) {
         return KdenlivePackageType::Snap;
     }

     QString appPath = qApp->applicationDirPath();
     if (appPath.contains(QStringLiteral("/tmp/.mount_"))) {
         return KdenlivePackageType::AppImage;
     }

     return KdenlivePackageType::Unknown;
#endif
}

static void resetConfig()
{
    // Delete config file
    KSharedConfigPtr config = KSharedConfig::openConfig();
    if (config->name().contains(QLatin1String("kdenlive"))) {
        // Make sure we delete our config file
        QFile f(QStandardPaths::locate(QStandardPaths::GenericConfigLocation, config->name(), QStandardPaths::LocateFile));
        if (f.exists()) {
            qDebug() << " = = = =\nGOT Deleted file: " << f.fileName();
            f.remove();
        }
    }

    // Delete xml ui rc file
    const QString configFile = QStandardPaths::locate(QStandardPaths::GenericDataLocation, QStringLiteral("kxmlgui5/kdenlive/kdenliveui.rc"));

    if (configFile.isEmpty()) {
        return;
    }
    QFile f(configFile);
    if (!f.open(QIODevice::ReadOnly)) {
        return;
    }

    bool shortcutFound = false;
    QDomDocument doc;
    doc.setContent(&f);
    f.close();
    if (!doc.documentElement().isNull()) {
        QDomElement shortcuts = doc.documentElement().firstChildElement(QStringLiteral("ActionProperties"));
        if (!shortcuts.isNull()) {
            qDebug() << "==== FOUND CUSTOM SHORTCUTS!!!";
            // Copy the original settings and append custom shortcuts
            QFile f2(QStringLiteral(":/kxmlgui5/kdenlive/kdenliveui.rc"));
            if (f2.exists() && f2.open(QIODevice::ReadOnly)) {
                QDomDocument doc2;
                doc2.setContent(&f2);
                f2.close();
                if (!doc2.documentElement().isNull()) {
                    doc2.documentElement().appendChild(doc2.importNode(shortcuts, true));
                    shortcutFound = true;
                    if (f.open(QIODevice::WriteOnly | QIODevice::Text)) {
                        // overwrite local xml config
                        QTextStream out(&f);
                        out << doc2.toString();
                        f.close();
                    }
                }
            }
        }
    }
    if (!shortcutFound) {
        // No custom shortcuts found, simply delete the xmlui file
        f.remove();
    }
}

class Application : public QApplication
{
public:
    QUrl url;
    Application(int &argc, char **argv)
        : QApplication(argc, argv)
    {
    }
protected:
    bool event(QEvent *event) override
    {
        if (event->type() == QEvent::FileOpen) {
            QFileOpenEvent *openEvent = static_cast<QFileOpenEvent *>(event);
            // Trigger opening
            if (Core::self()) {
                pCore->openUrl(openEvent->file());
            } else {
                url = QUrl::fromLocalFile(openEvent->file());
            }
            return true;
        } else
            return QApplication::event(event);
    }
};

// Craft theme QSS (Phase 30 data/artcraft/mcplive-craft.qss, A18 wiring).
// The file was installed by nobody and loaded by nobody. Loading is
// opt-in for now, on purpose: the shipped QSS is shallow (no :focus or
// :disabled states in the Phase 30 version), so forcing it on every user
// would hide keyboard focus. Enable with MCPLIVE_CRAFT_THEME=1 (installed
// file) or MCPLIVE_CRAFT_QSS=/path/to/file.qss (explicit file, wins).
// Making it a real user setting/default is a product decision once the
// QSS covers focus/disabled/selection states (see A07 theme report).
static void applyCraftThemeIfRequested(QApplication &app)
{
    QString qssPath = qEnvironmentVariable("MCPLIVE_CRAFT_QSS");
    if (qssPath.isEmpty()) {
        if (qEnvironmentVariable("MCPLIVE_CRAFT_THEME") != QLatin1String("1")) {
            return;
        }
        qssPath = QStandardPaths::locate(QStandardPaths::GenericDataLocation, QStringLiteral("kdenlive/artcraft/mcplive-craft.qss"));
        if (qssPath.isEmpty()) {
            qssPath = QStandardPaths::locate(QStandardPaths::GenericDataLocation, QStringLiteral("mcplive/artcraft/mcplive-craft.qss"));
        }
    }
    QFile qssFile(qssPath);
    if (!qssPath.isEmpty() && qssFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        app.setStyleSheet(app.styleSheet() + QString::fromUtf8(qssFile.readAll()));
    }
}

int main(int argc, char *argv[])
{
    int result = EXIT_SUCCESS;
    StartupTrace::mark("main entry");
#ifdef BUILD_MCP
    // Fast path for the stdio bridge: it is a pure byte relay between the
    // MCP client and the running GUI (see Mcp::runBridge) and never opens a
    // window, so it must not pay for QApplication (display connection, icon
    // theme, widget style, QML style, about data) before dispatch. It also
    // has to work with no display at all, where QApplication would abort.
    // Only the unambiguous form takes this path; combinations that the full
    // parser rejects (--mcp/--mcp-http, positional arguments, --help,
    // --version) fall through to the normal startup below so their error
    // messages and exit codes stay exactly as before.
    {
        bool bridge = false;
        bool fallThrough = false;
        for (int i = 1; i < argc; ++i) {
            if (qstrcmp(argv[i], "--mcp-bridge") == 0) {
                bridge = true;
            } else {
                // Anything else (other modes, positionals, --help/--version,
                // unknown options) keeps the full parser's behaviour.
                fallThrough = true;
            }
        }
        if (bridge && !fallThrough) {
            Mcp::installStderrLogRedirect();
            QCoreApplication app(argc, argv);
            StartupTrace::mark("mcp-bridge fast path");
            return Mcp::runBridge();
        }
    }
#endif
#ifdef BUILD_MCP
    // In --mcp/--mcp-bridge mode stdout is the MCP protocol channel, so divert Qt/KF/MLT
    // logging to stderr as early as possible, before the QApplication and
    // the command line parser exist. Scan of the raw argv (exact --mcp, or
    // --mcp-http with its value attached or separate); the options
    // themselves are registered with the parser below. --mcp-http alone
    // does not use stdout as a protocol channel, but gets the same redirect
    // so MCP logs always land on stderr.
    for (int i = 1; i < argc; ++i) {
        if (qstrcmp(argv[i], "--mcp") == 0 || qstrcmp(argv[i], "--mcp-bridge") == 0 || qstrcmp(argv[i], "--mcp-http") == 0 || qstrncmp(argv[i], "--mcp-http=", 11) == 0) {
            Mcp::installStderrLogRedirect();
            break;
        }
    }
#endif
#ifdef USE_DRMINGW
    ExcHndlInit();
#endif

#ifdef Q_OS_MAC
    // Launcher and Spotlight on macOS are not setting this environment
    // variable needed by setlocale() as used by MLT.
    if (QProcessEnvironment::systemEnvironment().value(MLT_LC_NAME).isEmpty()) {
        qputenv(MLT_LC_NAME, QLocale().name().toUtf8());

        QLocale localeByName(QLocale(QLocale().language(), QLocale().script(), QLocale().territory()));
        if (QLocale().decimalPoint() != localeByName.decimalPoint()) {
            // If region's numeric format does not match the language's, then we run
            // into problems because we told MLT and libc to use a different numeric
            // locale than actually in use by Qt because it is unable to give numeric
            // locale as a set of ISO-639 codes.
            QLocale::setDefault(localeByName);
            qputenv("LANG", QLocale().name().toUtf8());
        }
    }
#endif

    // Force QDomDocument to use a deterministic XML attribute order
    QHashSeed::setDeterministicGlobalSeed();

#ifdef CRASH_AUTO_TEST
    Logger::init();
#endif

#if defined(Q_OS_WIN)
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Direct3D11);
#elif defined(Q_OS_MACOS)
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Metal);
#else
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    QCoreApplication::setAttribute(Qt::AA_UseDesktopOpenGL, true);
#endif

    // Block MLT Qt5 module to prevent crashes
    qputenv("MLT_REPOSITORY_DENY", "libmltqt:libmltglaxnimate");

    // TODO: is it a good option ?
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts, true);

    // trigger initialisation of proper icon theme
    KIconTheme::initTheme();

    Application app(argc, argv);
    StartupTrace::mark("QApplication created");

    // Default to org.kde.desktop style unless the user forces another style
    if (qEnvironmentVariableIsEmpty("QT_QUICK_CONTROLS_STYLE")) {
        QQuickStyle::setStyle(QStringLiteral("org.kde.desktop"));
    }

    // trigger initialisation of proper application style
    KStyleManager::initStyle();

    applyCraftThemeIfRequested(app);

    // Try to detect package type
    KdenlivePackageType packageType = getPackageType();

    // use a dedicated config file for sandbox packages,
    // however the next lines have no effect if the --config cmd option is used
    QString packageName;
    switch (packageType) {
    case KdenlivePackageType::AppImage:
        packageName = QStringLiteral("appimage");
        break;
    case KdenlivePackageType::Flatpak:
        packageName = QStringLiteral("flatpak");
        break;
    case KdenlivePackageType::Snap:
        packageName = QStringLiteral("snap");
        break;
    case KdenlivePackageType::WindowsAppStore:
        packageName = QStringLiteral("windows-appstore");
        break;
    default:
        break;
    }
    if (!packageName.isEmpty()) {
        KConfig::setMainConfigName(QStringLiteral("kdenlive-%1rc").arg(packageName));
    }

    KLocalizedString::setApplicationDomain("kdenlive");

    // Create KAboutData
    QString otherText = i18n("Please report bugs to <a href=\"%1\">%2</a>", QStringLiteral("https://bugs.kde.org/enter_bug.cgi?product=kdenlive"),
                             QStringLiteral("https://bugs.kde.org/"));

    KAboutData aboutData(QByteArray("mcplive"), i18n("MCPLive"), KDENLIVE_VERSION, i18n("An open source video editor."), KAboutLicense::GPL_V3,
                         i18n("Copyright © 2007–2025 Kdenlive authors"), otherText, QStringLiteral("https://kdenlive.org"));
    // main developers (alphabetical)
    aboutData.addAuthor(i18n("Jean-Baptiste Mardelle"), i18n("Core team member, main developer and maintainer, MLT, and KDE SC 4 / KF5 port"), QStringLiteral("jb@kdenlive.org"));
    // active developers with major involvement
    aboutData.addAuthor(i18n("Julius Künzel"), i18n("Core team member, feature development, packaging, bug fixing"), QStringLiteral("julius.kuenzel@kde.org"));
    aboutData.addAuthor(i18n("Vincent Pinon"), i18n("KF5 port, Windows cross-build, packaging, bug fixing"), QStringLiteral("vpinon@kde.org"));
    // other active developers (alphabetical)
     aboutData.addAuthor(i18n("Eric Jiang"), i18n("Bug fixing and test improvements"), QStringLiteral("erjiang@alumni.iu.edu"));
    // non active developers with major improvement (alphabetical)
    aboutData.addAuthor(i18n("Simon A. Eugster"), i18n("Color scopes, decimal separator issue, bug fixing"), QStringLiteral("simon.eu@gmail.com"));
    aboutData.addAuthor(i18n("Jason Wood"), i18n("Original KDE 3 version author (not active anymore)"), QStringLiteral("jasonwood@blueyonder.co.uk"));
    // non developers (alphabetical)
    aboutData.addCredit(i18n("Farid Abdelnour"), i18n("Logo, promotion, testing"));
    aboutData.addCredit(i18n("balooii"),  i18n("Monitor, scopes, and timeline QOL improvements"));
    aboutData.addCredit(i18n("Nicolas Carion"), i18n("Code re-architecture & timeline rewrite (2019)"));
    aboutData.addCredit(i18n("Dan Dennedy"), i18n("MLT maintainer, Bug fixing, etc."));
    aboutData.addCredit(i18n("Darby Johnston"), i18n("OTIO rewrite"));
    aboutData.addCredit(i18n("Bernd Jordan"), i18n("Core team member, documentation, effect UI and testing, community support"));
    aboutData.addCredit(i18n("Eugen Mohr"), i18n("Core team member, documentation maintainer, bug triaging, testing"));
    aboutData.addCredit(i18n("Nara Oliveira"), i18n("Logo"));
    aboutData.addCredit(i18n("Bruno Santos"), i18n("Testing"));
    aboutData.addCredit(i18n("Massimo Stella"), i18n("Core team member, expert advice, testing"));

    aboutData.setTranslator(i18nc("KDE translation teams", "KDE Translation Teams"), QString());
    aboutData.setOrganizationDomain(QByteArray("ultimate.quack"));

    aboutData.addComponent(aboutData.displayName(), QString(), KDENLIVE_FULL_VERSION_STRING, aboutData.homepage());

    aboutData.addComponent(i18n("MLT"), i18n("Open source multimedia framework."), mlt_version_get_string(),
                           QStringLiteral("https://mltframework.org") /*, KAboutLicense::LGPL_V2_1*/);
    aboutData.addComponent(i18n("FFmpeg"), i18n("A complete, cross-platform solution to record, convert and stream audio and video."),
                           QString::fromLocal8Bit(av_version_info()), QStringLiteral("https://ffmpeg.org"));

    aboutData.setDesktopFileName(QStringLiteral("ultimate.quack.mcplive"));

    // Set application data
    KAboutData::setApplicationData(aboutData);
#ifndef Q_OS_MACOS // skip this on macOS to have proper mime-type icon visible
    app.setWindowIcon(QIcon(QStringLiteral(":/pics/kdenlive.png")));
#endif

    app.setAttribute(Qt::AA_DontCreateNativeWidgetSiblings, true);

    // Create command line parser with options
    QCommandLineParser parser;
    aboutData.setupCommandLine(&parser);

    // config option is processed in KConfig (src/core/kconfig.cpp)
    parser.addOption(QCommandLineOption(QStringLiteral("config"), i18n("Set a custom config file name."), QStringLiteral("config file")));
    QCommandLineOption mltPathOption(QStringLiteral("mlt-path"), i18n("Set the path for MLT environment."), QStringLiteral("mlt-path"));
    parser.addOption(mltPathOption);
    QCommandLineOption mltLogLevelOption(QStringLiteral("mlt-log"), i18n("Set the MLT log level. Leave this unset for level \"warning\"."),
                                         QStringLiteral("verbose/debug"));
    parser.addOption(mltLogLevelOption);
    QCommandLineOption clipsOption(QStringLiteral("i"), i18n("Comma separated list of files to add as clips to the bin."), QStringLiteral("clips"));
    parser.addOption(clipsOption);

    // render options
    QCommandLineOption renderOption(QStringLiteral("render"), i18n("Directly render the project and exit."));
    parser.addOption(renderOption);

    QCommandLineOption presetOption(QStringLiteral("render-preset"), i18n("Kdenlive render preset name (MP4-H264/AAC will be used if none given)."),
                                    QStringLiteral("renderPreset"), QString());
    parser.addOption(presetOption);

    QCommandLineOption exitOption(QStringLiteral("render-async"),
                                  i18n("Exit after (detached) render process started, without this flag it exists only after it finished."));
    parser.addOption(exitOption);

    QCommandLineOption disableWelcome(QStringLiteral("no-welcome"), i18n("Do not show any welcome screen."));
    parser.addOption(disableWelcome);

    QCommandLineOption debugOption(QStringLiteral("debug"), i18n("Show some development specific features in the UI, disable all exclude lists for assets."));
    parser.addOption(debugOption);

    QCommandLineOption saveDebugOption(QStringLiteral("setup-report"), i18n("Save a json report about components in the given path."), QStringLiteral("reportFile"));
    parser.addOption(saveDebugOption);

    QCommandLineOption verifyOption(QStringLiteral("verify-file"), i18n("Verify whether a Kdenlive project file is valid, print details, and exit."));
    parser.addOption(verifyOption);

    // MCP server mode. Registered even when built without MCP support so
    // that --mcp/--mcp-http/--mcp-bridge fail with a clear message instead
    // of "unknown option".
    QCommandLineOption mcpOption(QStringLiteral("mcp"),
                                 i18n("Run as an MCP (Model Context Protocol) server over stdio. An optional project file may be given as positional argument."));
    parser.addOption(mcpOption);
    QCommandLineOption mcpHttpOption(
        QStringLiteral("mcp-http"),
        i18n("Also serve MCP over Streamable HTTP on 127.0.0.1:<port> (requires a bearer token in the MCPLIVE_MCP_TOKEN environment variable). "
             "Without --mcp, HTTP is the only transport and the server runs until SIGINT/SIGTERM."),
        QStringLiteral("port"));
    parser.addOption(mcpHttpOption);
    QCommandLineOption mcpBridgeOption(QStringLiteral("mcp-bridge"),
                                       i18n("Bridge stdio to the MCP server of the running GUI instance (requires MCP enabled in the editor settings). "
                                            "Exits with an error when no GUI instance is found; never opens a window."));
    parser.addOption(mcpBridgeOption);

    parser.addPositionalArgument(QStringLiteral("file"), i18n("Kdenlive document to open."));
    parser.addPositionalArgument(QStringLiteral("rendering"), i18n("Output file for rendered video."));

    // Parse command line
    parser.process(app);
    StartupTrace::mark("command line parsed");
    aboutData.processCommandLine(&parser);

    if (parser.isSet(mcpBridgeOption)) {
#ifdef BUILD_MCP
        // stdio <-> GUI bridge shim; mutually exclusive with the headless
        // server modes and takes no project argument (the GUI owns it).
        if (parser.isSet(mcpOption) || parser.isSet(mcpHttpOption)) {
            fprintf(stderr, "--mcp-bridge cannot be combined with --mcp/--mcp-http.\n");
            return EXIT_FAILURE;
        }
        if (!parser.positionalArguments().isEmpty()) {
            fprintf(stderr, "--mcp-bridge takes no positional arguments (the running GUI owns the project).\n");
            return EXIT_FAILURE;
        }
        return Mcp::runBridge();
#else
        fprintf(stderr, "This build has no MCP support (built with BUILD_MCP=OFF); --mcp-bridge is unavailable.\n");
        return EXIT_FAILURE;
#endif
    }

    if (parser.isSet(mcpOption) || parser.isSet(mcpHttpOption)) {
#ifdef BUILD_MCP
        // Headless MCP server. The optional positional argument is the
        // project to open; stdout belongs to the protocol from here (in
        // stdio mode). --mcp selects stdio, --mcp-http <port> selects
        // HTTP; both together serve both transports, --mcp-http alone is
        // HTTP-only. See Mcp::HeadlessOptions for lifecycle/token rules.
        if (parser.positionalArguments().count() > 1) {
            fprintf(stderr, "MCP mode takes at most one positional argument (the project file to open).\n");
            return EXIT_FAILURE;
        }
        Mcp::HeadlessOptions mcpOptions;
        mcpOptions.projectPath = parser.positionalArguments().isEmpty() ? QString() : parser.positionalArguments().constFirst();
        mcpOptions.stdio = parser.isSet(mcpOption);
        if (parser.isSet(mcpHttpOption)) {
            bool portOk = false;
            const uint port = parser.value(mcpHttpOption).toUInt(&portOk);
            if (!portOk || port == 0 || port > 65535) {
                fprintf(stderr, "Invalid --mcp-http port \"%s\": expected an integer between 1 and 65535.\n",
                        qPrintable(parser.value(mcpHttpOption)));
                return EXIT_FAILURE;
            }
            mcpOptions.httpPort = static_cast<quint16>(port);
        }
        return Mcp::runHeadless(mcpOptions);
#else
        fprintf(stderr, "This build has no MCP support (built with BUILD_MCP=OFF); --mcp/--mcp-http/--mcp-bridge are unavailable.\n");
        return EXIT_FAILURE;
#endif
    }

    if (parser.isSet(saveDebugOption)) {
        const QString outputFilename = parser.value(saveDebugOption);
        if (!outputFilename.isEmpty()) {

            if (!Core::build(packageType, true)) {
                return EXIT_FAILURE;
            }
            pCore->initHeadless({});
            qDebug() << "Writing to" << outputFilename;
            if (!pCore->writeJSONSetupReport(outputFilename)) {
                return EXIT_FAILURE;
            }
            app.processEvents();
            Core::clean();
            app.processEvents();
        } else {
            qCritical() << "You need to provide a valid file path to the --setup-report command line option.";
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    }

    QUrl renderUrl;
    QString presetName;
    QStringList clipsToLoad;
    if (parser.positionalArguments().count() != 0) {
        const QString inputFilename = parser.positionalArguments().at(0);
        const QFileInfo fileInfo(inputFilename);
        app.url = QUrl(inputFilename);
        if (fileInfo.exists() || app.url.scheme().isEmpty()) { // easiest way to detect "invalid"/unintended URLs is no scheme
            app.url = QUrl::fromLocalFile(fileInfo.absoluteFilePath());
        }
        if (parser.positionalArguments().count() > 1) {
            if (parser.isSet(renderOption)) {
                // Output render
                const QString outputFilename = parser.positionalArguments().at(1);
                const QFileInfo outFileInfo(outputFilename);
                if (!outFileInfo.exists()) {
                    // easiest way to detect "invalid"/unintended URLs is no scheme
                    renderUrl = QUrl::fromLocalFile(outFileInfo.absoluteFilePath());
                }
            } else {
                // We may want to open several clips in a project
                if (!app.url.isEmpty()) {
                    // Check if first url is not a .kdenlive project file
                    if (!app.url.toLocalFile().endsWith(QLatin1String(".kdenlive"))) {
                        if (!ProjectManager::isKdenliveProjectFile(app.url)) {
                            // We are trying to open clips
                            clipsToLoad << app.url.toLocalFile();
                            app.url.clear();
                        }
                    }
                    for (int i = 1; i < parser.positionalArguments().count(); i++) {
                        const QString outputFilename = parser.positionalArguments().at(i);
                        const QFileInfo outFileInfo(outputFilename);
                        if (outFileInfo.exists()) {
                            clipsToLoad << outFileInfo.absoluteFilePath();
                        }
                    }
                }
            }
        }
    }

    if (parser.isSet(verifyOption)) {
        if (app.url.isEmpty()) {
            qCritical() << "You need to provide a project file to verify from the command line.";
            return EXIT_FAILURE;
        }
        if (!app.url.isLocalFile() || !QFileInfo::exists(app.url.toLocalFile())) {
            qCritical() << "File does not exist:" << app.url.toString();
            return EXIT_FAILURE;
        }
        if (!Core::build(packageType, true)) {
            qCritical() << "Failed to initialize Kdenlive core.";
            return EXIT_FAILURE;
        }
        pCore->initHeadless(app.url);
        app.processEvents();

        KdenliveDoc *doc = pCore->currentDoc();
        if (!doc) {
            qCritical() << "Verification failed: Unable to load project file:" << app.url.toLocalFile();
            Core::clean();
            return EXIT_FAILURE;
        }

        if (!doc->checkConsistency()) {
            qCritical() << "Verification failed: Project file failed consistency checks:" << app.url.toLocalFile();
            pCore->projectManager()->closeCurrentDocument(false, false);
            Core::clean();
            return EXIT_FAILURE;
        }

        qInfo() << "SUCCESS: Project file is valid:" << app.url.toLocalFile();
        pCore->projectManager()->closeCurrentDocument(false, false);
        app.processEvents();
        Core::clean();
        app.processEvents();
        return EXIT_SUCCESS;
    }

    if (parser.isSet(renderOption)) {
        if (app.url.isEmpty()) {
            qCritical() << "You need to give a valid file if you want to render from the command line.";
            return EXIT_FAILURE;
        }
        if (renderUrl.isEmpty()) {
            qCritical() << "You need to give a non existing output file to render from the command line.";
            return EXIT_FAILURE;
        }
        if (parser.isSet(presetOption)) {
            presetName = parser.value(presetOption);
        } else {
            presetName = QStringLiteral("MP4-H264/AAC");
            qDebug() << "No render preset given, using default:" << presetName;
        }
        if (!Core::build(packageType, true)) {
            return EXIT_FAILURE;
        }
        pCore->initHeadless(app.url);
        app.processEvents();

        // ensure we have a proper kdenlive_render path, particular important for AppImage
        Wizard::fixKdenliveRenderPath();

        RenderRequest *renderrequest = new RenderRequest();
        renderrequest->setOutputFile(renderUrl.toLocalFile());
        renderrequest->loadPresetParams(presetName);
        // request->setPresetParams(m_params);
        renderrequest->setDelayedRendering(false);
        renderrequest->setProxyRendering(false);
        renderrequest->setEmbedSubtitles(false);
        renderrequest->setTwoPass(false);
        renderrequest->setAudioFilePerTrack(false);

        /*bool guideMultiExport = false;
        int guideCategory = m_view.guideCategoryChooser->currentCategory();
        renderrequest->setGuideParams(m_guidesModel, guideMultiExport, guideCategory);*/

        renderrequest->setOverlayData(QString());
        std::vector<RenderRequest::RenderJob> renderjobs = renderrequest->process();
        app.processEvents();

        if (!renderrequest->errorMessages().isEmpty()) {
            qInfo() << "The following errors occurred while trying to render:\n" << renderrequest->errorMessages().join(QLatin1Char('\n'));
        }

        int exitCode = EXIT_SUCCESS;

        for (const auto &job : renderjobs) {
            QStringList argsJob = RenderRequest::argsByJob(job, false);
            if (parser.value(mltLogLevelOption) == QStringLiteral("debug")) {
                argsJob << "--debug";
            }
            qDebug() << "* CREATED JOB WITH ARGS: " << argsJob;
            qDebug() << "starting kdenlive_render process using: " << KdenliveSettings::kdenliverendererpath();
            if (!parser.isSet(exitOption)) {
                if (QProcess::execute(KdenliveSettings::kdenliverendererpath(), argsJob) != EXIT_SUCCESS) {
                    exitCode = EXIT_FAILURE;
                    break;
                }
            } else {
                if (!QProcess::startDetached(KdenliveSettings::kdenliverendererpath(), argsJob)) {
                    qCritical() << "Error starting render job" << argsJob;
                    exitCode = EXIT_FAILURE;
                    break;
                } else {
                    KNotification::event(QStringLiteral("RenderStarted"), i18n("Rendering %1 started", job.outputPath), QPixmap());
                }
            }
        }
        /*QMapIterator<QString, QString> i(rendermanager->m_renderFiles);
        while (i.hasNext()) {
            i.next();
            // qDebug() << i.key() << i.value() << rendermanager->startRendering(i.key(), i.value(), {});
        }*/
        pCore->projectManager()->closeCurrentDocument(false, false);
        app.processEvents();
        Core::clean();
        app.processEvents();
        return exitCode;
    }

#ifdef Q_OS_WIN
#include <stdlib.h>
    QString path = getShortPath(qApp->applicationDirPath()) + QLatin1Char(';') + qEnvironmentVariable("PATH");
    _wputenv_s(L"PATH", path.toStdWString().c_str());
#endif

    if (QQuickWindow::graphicsApi() == QSGRendererInterface::Vulkan) {
        qWarning() << "::: Detected QML VULKAN backend, switching to OpenGL...";
        QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    }

#ifndef NODBUS
    // Init DBus services
    KDBusService programDBusService;
#endif

    // qApp->processEvents(QEventLoop::AllEvents);

#if defined(KF5_USE_CRASH)
    KCrash::initialize();
#endif

    if (parser.value(mltLogLevelOption) == QStringLiteral("verbose")) {
        mlt_log_set_level(MLT_LOG_VERBOSE);
    } else if (parser.value(mltLogLevelOption) == QStringLiteral("debug")) {
        mlt_log_set_level(MLT_LOG_DEBUG);
    }
    if (parser.isSet(clipsOption)) {
        clipsToLoad = parser.value(clipsOption).split(QLatin1Char(','));
    }

    KDDockWidgets::initFrontend(KDDockWidgets::FrontendType::QtWidgets);

    if (!Core::build(packageType, false, parser.isSet(debugOption), app.url.isEmpty() && clipsToLoad.isEmpty() && !parser.isSet(disableWelcome))) {
        // App is crashing, delete config files and restart
        result = EXIT_CLEAN_RESTART;
    } else {
        StartupTrace::mark("Core::build done, entering initGUI");
        pCore->initGUI(parser.value(mltPathOption), app.url, clipsToLoad);
        StartupTrace::mark("initGUI done, entering event loop");
        result = app.exec();
    }
    Core::clean();
    if (result == EXIT_RESTART || result == EXIT_CLEAN_RESTART) {
        qCDebug(KDENLIVE_LOG) << "restarting app";
        if (result == EXIT_CLEAN_RESTART) {
            resetConfig();
        }
        QStringList progArgs;
        if (argc > 1) {
            // Start at 1 to remove app name
            for (int i = 1; i < argc; i++) {
                progArgs << QString(argv[i]);
            }
        }
        auto *restart = new QProcess;
        restart->start(app.applicationFilePath(), progArgs);
        restart->waitForReadyRead();
        restart->waitForFinished(1000);
        result = EXIT_SUCCESS;
    }
    return result;
}
