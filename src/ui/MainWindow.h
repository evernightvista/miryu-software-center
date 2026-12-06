#pragma once

#include <KXmlGuiWindow>
#include <KSharedConfig>

#include "../core/FlatpakApp.h"
#include "../core/Package.h"

#include <atomic>

class QStackedWidget;
class QTreeView;
class QSplitter;
class QCheckBox;
class QComboBox;
class QLineEdit;
class QLabel;
class QProgressBar;
class QPushButton;
class KLineEdit;
class KComboBox;
class QToolButton;
class QDialog;
class QTextBrowser;
class QProcess;
class QFrame;
class QEvent;

namespace Miryu {
class Package;
class Repository;
class Backend;
class PackageModel;
class QueueModel;
class RepoModel;
class PackageView;
class PackageInfoWidget;
class QueueView;
class RepoView;
class ProgressDialog;
class TransactionResultDialog;
class FlatpakBackend;
class FlatpakPage;
class AppImagePage;
class AdvancedOpsDialog;
class UpdateChecker;
struct TransactionResult;

class MainWindow : public KXmlGuiWindow
{
    Q_OBJECT

public:
    explicit MainWindow(Backend *backend, QWidget *parent = nullptr);
    ~MainWindow();

    // Idempotent cleanup for every exit path, including application quit and
    // termination signals that do not deliver a QCloseEvent.
    void prepareForQuit();

    void loadInitialData();

    // Install RPM files passed on the command line.
    void installLocalRpmFiles(const QStringList &filePaths);

    // "开始更新" entry point used by the miryu-software-check tray item
    // (miryu-software-center --update): opens the Updates page and, once the
    // update list has been loaded, queues every update and opens the
    // transaction confirmation dialog (same path as "Select All" + "Apply").
    void startUpdateFlow();

    // "查看更新" entry point (tray icon click / notification action,
    // miryu-software-center --show-updates): opens the Updates page only —
    // the update list is loaded and displayed, nothing is queued or applied.
    void showUpdatesPage();

protected:
    void closeEvent(QCloseEvent *event) override;
    void changeEvent(QEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private Q_SLOTS:
    void onSearch();
    void onFilterChanged();
    void onPackageSelected(const QModelIndex &index);
    void onQueuePackage(const Miryu::Package &pkg);
    void onPackagesQueued(const QList<Miryu::Package> &packages);
    void onUnqueuePackage(const QString &nevra);
    void onApplyQueue();
    void onClearQueue();
    // Queue every package currently shown in the Updates list — the
    // "Select All" toolbar action. Only present on the Updates page (the
    // Packages page mixes installed / available / update / downgrade states,
    // so a blanket "queue everything" would be ambiguous).
    void onSelectAllUpdates();
    // Counterpart of onSelectAllUpdates(): unqueue every package shown in
    // the Updates list ("Deselect All").
    void onDeselectAllUpdates();
    void onRefresh();
    void onReloadData();
    void onRefreshInstalledPackages();
    void onSystemUpgrade();
    void onLoadUpdates(bool refreshMetadata = false);
    void onDistroSync();
    void onRefreshMetadata();
    void onAdvancedOps();
    void onInstallLocalRpm();
    // "检查更新频率设置"（File menu): opens the dialog that selects how
    // often the standalone miryu-software-check binary may notify the user
    // about available updates (daily / weekly / monthly / never).
    void onUpdateNotifySettings();
    void launchLinglongStore();
    void showAboutDialog();
    // Refresh ONLY the repository list shown on the Repositories page
    // (the page-level "Refresh Software Repository List" button). Asks the
    // dnf5daemon to expire its in-memory cache and re-read every repo from
    // disk, then reloads the model. Cheaper than onReloadData() (which
    // additionally re-downloads repository metadata for the package list).
    void onRefreshRepoList();
    // Page-level "Add Copr Repository" button on the Repositories page.
    // Drives the full Copr-add dialog flow: input the Copr address,
    // scan the existing repo files for a duplicate, confirm with the user,
    // polkit-authenticate via the helper script, then report the result.
    void onAddCoprRepo();

    void onPackagesLoaded(int filter, const QList<Miryu::Package> &packages);
    void onSearchCompleted(const QList<Miryu::Package> &packages);
    void onRepositoriesLoaded(const QList<Miryu::Repository> &repos);
    void onUpdatesLoaded(const QList<Miryu::Package> &updates);
    // Result of the Flatpak update probe; merged with the RPM update list on
    // the Updates page.
    void onFlatpakUpdatesLoaded(const QList<Miryu::FlatpakApp> &apps);
    void onTransactionProgress(const QString &message, int percent);
    void onDownloadProgress(const QString &downloadId, qint64 total, qint64 downloaded);
    // Drives the modal ProgressDialog with the *overall* (aggregated)
    // progress reported by the backend. During the download phase this is
    // the overall percent across every active download; during the install
    // phase it is the overall percent across all transaction actions. The
    // phase string identifies which message the dialog should show.
    void onOverallProgress(int percent, const QString &phase, const QString &message,
                           const QString &detail);
    void onRepoKeyImportRequest(const QString &keyId, const QStringList &userIds,
                                const QString &fingerprint, const QString &url,
                                qint64 timestamp);
    void onError(const QString &error);
    void onUpdatesAvailable(int count);

private:
    void setupActions();
    void setupUI();
    void setupSidebar();
    void applySidebarStyle();
    void updateStatusBar();
    // Enable / disable the per-page "Apply" buttons (Packages & Updates)
    // according to whether the queue model currently holds any pending
    // transaction. Called from updateStatusBar() and every queue mutation.
    void updateApplyButtons();
    void switchToPage(int page);
    void doRefreshMetadataWithLog();
    void doDistroSyncWithLog();
    void runRpmInstallWithPolkit(const QStringList &files, bool offline);
    // Scan every *.repo file under /usr/share/dnf5/repos.d and
    // /etc/yum.repos.d for a `baseurl` line pointing at
    // https://download.copr.fedorainfracloud.org/results/<coprAddr>/...
    // Returns true if such a baseurl is found, i.e. the Copr repo is
    // already configured on the system. The lookup is case-insensitive
    // and ignores trailing slashes / extra path components, so a repo
    // file whose baseurl is `.../results/evernightvista/evernight-vista/
    // fedora-$releasever-$basearch/` matches the user-supplied
    // `evernightvista/evernight-vista`.
    bool coprRepoAlreadyConfigured(const QString &coprAddr) const;
    // Run the polkit-gated `miryu-add-copr` helper to add a Copr
    // repository. Blocks the calling (worker) thread for up to ~20 minutes
    // (the polkit authentication window plus dnf5 copr enable runtime).
    // Returns a parsed result; see CoprAddResult for the fields. The raw
    // dnf5 output is preserved in `rawOutput` for diagnostics.
    struct CoprAddResult {
        bool cancelled = false;       // polkit auth dismissed / failed
        bool success = false;         // repo file written, dnf5 exit 0
        bool incompatible = false;    // project doesn't ship this chroot
        bool notFound = false;        // project 404 / network unreachable
        QString platform;             // e.g. "fedora-45-x86_64"
        QString availableChroots;     // supported chroots (incompatible case)
        QString rawOutput;            // raw dnf5 output, for diagnostics
    };
    CoprAddResult runCoprAddHelper(const QString &coprAddr) const;
    void createRestartBanner();
    void showInstalledPackages();
    void updateRestartBannerHeight();
    void checkRestartNeededOnStartup();
    void checkRestartNeeded(const Miryu::TransactionResult &result);
    void runNeedsRestartingCheck();
    void setRestartNeeded();
    QString currentBootId() const;
    // Returns the release string of the currently running kernel (e.g.
    // "6.8.10-200.fc39.x86_64"), read from /proc/sys/kernel/osrelease. Used
    // to detect whether a package queued for removal is the running kernel.
    QString runningKernelRelease() const;
    // Returns true if the given package is the currently running kernel
    // (name starts with "kernel" and its version-release.arch matches the
    // running kernel release string). Removing the running kernel would
    // leave the system unbootable, so such requests must be rejected.
    bool isRunningKernel(const Miryu::Package &pkg) const;
    // Show a transaction failure dialog. Handles three cases:
    //   1. brokenDependency — the solver reported unsatisfiable requires /
    //      conflicts; blocks the transaction with a "resolve dependencies"
    //      message and the raw problem text.
    //   2. protected package — dnf5 refused to touch a protected/essential
    //      package.
    //   3. generic — any other resolution failure, with the problem details.
    void showTransactionError(const Miryu::TransactionResult &result);
    void showTransactionSuccessMessage(const QString &message, bool offline);
    // Load package names listed as "suggest reboot" from the dnf5
    // configuration drop-in directories
    // (/usr/share/dnf5/suggest-reboot.d/*.conf and
    // /etc/dnf/suggest-reboot.d/*.conf). Each .conf file is INI-style; the
    // [main] section's "suggest_reboot" key holds a list of package names
    // (separated by ';' or whitespace) whose update requires a reboot.
    QStringList loadSuggestRebootPackages() const;
    bool nevraMatchesAnyPackage(const QString &nevra, const QStringList &packages) const;
    // Rebuild the Updates list from the RPM + Flatpak update sets (keeping
    // the queue markers in sync) and toggle the empty-state page.
    void updateUpdatesView();
    // Set the permanent status-bar badge; `count` is the total number of
    // available updates (RPM + Flatpak).
    void setUpdateCountLabel(int count);
    // Run the deferred "Start Updates" flow once both update probes have
    // reported, so Flatpak rows are queued together with RPM rows.
    void maybeRunPendingStartUpdates();
    // Build and confirm a transaction containing RPM and/or Flatpak updates.
    void applyRpmQueue(const QList<Miryu::Package> &packages,
                       const QList<Miryu::Package> &flatpakPackages = {});
    // Run the already-built dnf transaction after the summary was accepted.
    // A preceding successful Flatpak batch changes the final offline message.
    void runRpmTransaction(bool offline, bool flatpakUpdatesCompleted = false);
    // Apply Flatpak updates with live CLI progress, then optionally run the
    // prepared RPM transaction in the same progress dialog.
    void applyFlatpakUpdates(const QList<Miryu::Package> &flatpakPackages,
                             bool offline, bool runRpmAfter);

    Backend *m_backend;

    // Models
    PackageModel *m_packageModel;
    QueueModel *m_queueModel;
    RepoModel *m_repoModel;

    // UI
    QSplitter *m_mainSplitter;
    QStackedWidget *m_pageStack;
    QWidget *m_sidebar;
    QList<QToolButton*> m_sidebarButtons;

    // Package page
    QWidget *m_packagePage;
    KLineEdit *m_searchEdit;
    KComboBox *m_filterCombo;
    KComboBox *m_searchFieldCombo;
    PackageView *m_packageView;
    PackageInfoWidget *m_infoWidget;
    QPushButton *m_applyButton = nullptr;        // Packages page "Apply" — visible/enabled when queue non-empty

    // Queue page
    QWidget *m_queuePage;
    QueueView *m_queueView;

    // Updates page
    QWidget *m_updatesPage;
    PackageView *m_updatesView;
    QStackedWidget *m_updatesStack;
    QWidget *m_updatesCheckingPage = nullptr;   // shown while the probes are running
    QPushButton *m_updatesApplyButton = nullptr; // Updates page "Apply" — same behaviour as m_applyButton
    QPushButton *m_selectAllUpdatesButton = nullptr;   // Updates page "Select All"
    QPushButton *m_deselectAllUpdatesButton = nullptr; // Updates page "Deselect All"

    // Repo page
    QWidget *m_repoPage;
    RepoView *m_repoView;

    // Flatpak page
    QWidget *m_flatpakPage;
    FlatpakBackend *m_flatpakBackend;
    FlatpakPage *m_flatpakPageWidget;

    // AppImage management page (integration handled by Miryu App Launcher)
    AppImagePage *m_appImagePage = nullptr;

    // Advanced Ops dialog
    AdvancedOpsDialog *m_advancedOpsDialog;

    // Restart-needed banner
    QFrame *m_restartBanner = nullptr;
    // Combined icon/text content of the restart banner; its height is
    // tracked via eventFilter() so the banner hugs the wrapped text.
    QWidget *m_restartBannerDescLabel = nullptr;

    // Update checker
    UpdateChecker *m_updateChecker;

    // Updates page data: RPM updates (dnf5daemon) and Flatpak updates
    // (flatpak CLI) are probed independently and merged for display.
    QList<Miryu::Package> m_rpmUpdates;
    QList<Miryu::Package> m_flatpakUpdates;
    bool m_rpmUpdatesLoaded = false;
    bool m_flatpakUpdatesLoaded = true;   // no Flatpak probe in flight
    bool m_pendingStartUpdates = false;   // --update waiting for both probes

    // Progress
    QProgressBar *m_progressBar;
    QLabel *m_statusLabel;
    QLabel *m_queueCountLabel;
    QLabel *m_updateCountLabel;

    ProgressDialog *m_progressDialog;
    TransactionResultDialog *m_resultDialog;

    // Refresh-metadata log dialog
    QDialog *m_logDialog;
    QTextBrowser *m_logView;
    QProcess *m_logProcess;

    int m_currentPage = 0;

    // Set while closing to guard all async callbacks (QFutureWatcher, D-Bus
    // signal relays, etc.) against accessing a partially destroyed MainWindow.
    std::atomic<bool> m_closing{false};
    bool m_shutdownComplete = false;
};

}
