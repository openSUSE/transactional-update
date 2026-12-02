/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* SPDX-FileCopyrightText: Copyright SUSE LLC */

/*
  The Transaction class is the central API class for the lifecycle of a
  transaction: It will open and close transactions and execute commands in the
  correct context.
 */

#include "Transaction.hpp"
#include "Configuration.hpp"
#include "Log.hpp"
#include "Mount.hpp"
#include "Plugins.hpp"
#include "SnapshotManager.hpp"
#include "Snapshot.hpp"
#include "StateStore.hpp"
#include "Supplement.hpp"
#include "Util.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <ftw.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <selinux/context.h>
#include <selinux/restorecon.h>
#include <selinux/selinux.h>
#include <signal.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utime.h>
using namespace TransactionalUpdate;
namespace fs = std::filesystem;

static int inotifyFd;
std::vector<std::filesystem::path> inotifyExcludes;

class Transaction::impl {
public:
    void addSupplements();
    void snapMount();
    void closeSnapshot(bool aborted=false);
    void relabelRoot();
    int runCommand(char* argv[], bool inChroot, std::string* buffer);
    static int inotifyAdd(const char *pathname, const struct stat *sbuf, int type, struct FTW *ftwb);
    static int selinux_logging_callback(int type, const char *fmt, ...);
    int inotifyRead();
    std::unique_ptr<SnapshotManager> snapshotMgr;
    std::unique_ptr<Snapshot> snapshot;
    fs::path bindDir;
    std::vector<std::unique_ptr<Mount>> dirsToMount;
    Supplements supplements;
    pid_t pidCmd;
    bool keepIfError = false;
    bool discardIfNoChange = false;
};

Transaction::Transaction() : pImpl{std::make_unique<impl>()} {
    tulog.debug("Constructor Transaction");
    if (getenv("TRANSACTIONAL_UPDATE") != NULL) {
        throw std::runtime_error{"Cannot open a new transaction from within a running transaction."};
    }
    pImpl->snapshotMgr = SnapshotFactory::get();
}

Transaction::~Transaction() {
    tulog.debug("Destructor Transaction");

    if (inotifyFd != 0)
        close(inotifyFd);

    pImpl->dirsToMount.clear();
    if (!pImpl->bindDir.empty()) {
        try {
            fs::remove(pImpl->bindDir);
        }  catch (const std::exception &e) {
            tulog.error("ERROR: ", e.what());
        }
    }
    try {
        if (isInitialized() && !getSnapshot().empty() && fs::exists(getRoot())) {
            tulog.info("Discarding snapshot ", pImpl->snapshot->getUid(), ".");
            if (pImpl->keepIfError) {
                pImpl->closeSnapshot(true);
            } else {
                pImpl->snapshot->abort();
            }
            try {
                TransactionalUpdate::Plugins plugins{nullptr, pImpl->keepIfError};
                plugins.run("abort-post", pImpl->snapshot->getUid());
            } catch (int) {
            }
        }
    }  catch (const std::exception &e) {
        tulog.error("ERROR: ", e.what());
    }
}

bool Transaction::isInitialized() {
    return pImpl->snapshot ? true : false;
}

std::string Transaction::getSnapshot() {
    return pImpl->snapshot->getUid();
}

fs::path Transaction::getRoot() {
    return pImpl->snapshot->getRoot();
}

fs::path Transaction::getBindDir() {
    return pImpl->bindDir;
}

int Transaction::impl::selinux_logging_callback(int type, const char *fmt, ...) {
    va_list ap, ap_copy;
    va_start(ap, fmt);
    va_copy(ap_copy, ap);
    size_t size = vsnprintf(nullptr, 0, fmt, ap);
    va_end(ap);
    std::vector<char> se_buffer(size + 1);
    vsnprintf(se_buffer.data(), size, fmt, ap_copy);

    switch (type) {
        case SELINUX_ERROR:
            tulog.error("SELinux: ", se_buffer.data());
            break;
        default:
            tulog.info("SELinux: ", se_buffer.data());
            break;
    }
    va_end(ap_copy);

    return 0;
}

void Transaction::impl::snapMount() {
    if (unshare(CLONE_NEWNS) < 0) {
        throw std::runtime_error{"Creating new mount namespace failed: " + std::string(strerror(errno))};
    }

    // GRUB needs to have an actual mount point for the root partition, so
    // mount the snapshot directory on a temporary mount point
    char bindTemplate[] = "/tmp/transactional-update-XXXXXX";
    bindDir = mkdtemp(bindTemplate);
    std::unique_ptr<BindMount> mntBind{new BindMount{bindDir, MS_PRIVATE, true}};
    mntBind->setSource(snapshot->getRoot());
    mntBind->mount();

    if (config.get("MOUNT_DEV") == "true") {
        dirsToMount.push_back(std::make_unique<PropagatedBindMount>("/dev"));
    }
    dirsToMount.push_back(std::make_unique<BindMount>("/var/log"));

    Mount mntVar{"/var"};
    if (mntVar.isMount()) {
        if (fs::is_directory("/var/lib/zypp"))
            dirsToMount.push_back(std::make_unique<BindMount>("/var/lib/zypp"));
        dirsToMount.push_back(std::make_unique<BindMount>("/var/lib/ca-certificates"));
        if (fs::is_directory("/var/lib/alternatives"))
            dirsToMount.push_back(std::make_unique<BindMount>("/var/lib/alternatives"));
        if (fs::is_directory("/var/lib/selinux"))
            dirsToMount.push_back(std::make_unique<BindMount>("/var/lib/selinux"));
        if (is_selinux_enabled()) {
            // If packages installed files into /var (which is not allowed, but still happens), they will end
            // up in the root file system, but will always be shadowed by the real /var mount. Due to that they
            // also won't be relabelled at any time. During updates this may cause problems if packages try to
            // access those leftover directories with wrong permissions, so they have to be relabelled manually...
            if (fs::is_directory("/var/lib/selinux")) {
                BindMount selinuxVar("/var/lib/selinux", 0, true);
                selinuxVar.mount(bindDir);
            }
            BindMount selinuxEtc("/etc/selinux", 0, true);
            selinuxEtc.mount(bindDir);

            // restorecon keeps open file handles, so execute it in a child process - umount will fail otherwise
            pid_t childPid = fork();
            if (childPid < 0) {
                throw std::runtime_error{"Forking for SELinux relabelling failed: " + std::string(strerror(errno))};
            } else if (childPid == 0) {
                if (chroot(bindDir.c_str()) < 0) {
                    tulog.error("Chrooting to " + bindDir.native() + " for SELinux relabelling failed: " + std::string(strerror(errno)));
                    _exit(errno);
                }

                union selinux_callback se_callback;
                se_callback.func_log = selinux_logging_callback;
                selinux_set_callback(SELINUX_CB_LOG, se_callback);
                unsigned int restoreconOptions = SELINUX_RESTORECON_RECURSE | SELINUX_RESTORECON_IGNORE_DIGEST;
                if (tulog.level >= TULogLevel::Info)
                    restoreconOptions |= SELINUX_RESTORECON_VERBOSE;
                if (selinux_restorecon("/var", restoreconOptions) < 0) {
                    tulog.error("Relabelling of snapshot /var failed: " + std::string(strerror(errno)));
                    _exit(errno);
                }
                _exit(0);
            }
            else {
                int status;
                waitpid(childPid, &status, 0);
                if ((WIFEXITED(status) && WEXITSTATUS(status) != 0) || WIFSIGNALED(status)) {
                    throw std::runtime_error{"SELinux relabelling failed."};
                }
            }
        }
    }

    // Set up temporary directories, so changes will be discarded automatically
    dirsToMount.push_back(std::make_unique<BindMount>("/var/cache"));
    std::unique_ptr<Mount> mntTmp{new Mount{"/tmp"}};
    mntTmp->setType("tmpfs");
    mntTmp->setSource("tmpfs");
    dirsToMount.push_back(std::move(mntTmp));
    std::unique_ptr<Mount> mntRun{new Mount{"/run"}};
    mntRun->setType("tmpfs");
    mntRun->setSource("tmpfs");
    dirsToMount.push_back(std::move(mntRun));
    if (fs::exists("/run/systemd/journal"))
        dirsToMount.push_back(std::make_unique<BindMount>("/run/systemd/journal"));
    std::unique_ptr<Mount> mntVarTmp{new Mount{"/var/tmp"}};
    mntVarTmp->setType("tmpfs");
    mntVarTmp->setSource("tmpfs");
    dirsToMount.push_back(std::move(mntVarTmp));

    // Mount platform specific GRUB directories for GRUB updates
    if (fs::exists("/boot/grub2")) {
        for (auto& path: fs::directory_iterator("/boot/grub2")) {
            if (fs::is_directory(path)) {
                if (BindMount{path.path()}.isMount())
                    dirsToMount.push_back(std::make_unique<BindMount>(path.path()));
            }
        }
    }
    if (BindMount{"/boot/efi"}.isMount())
        dirsToMount.push_back(std::make_unique<BindMount>("/boot/efi"));
    if (BindMount{"/boot/zipl"}.isMount())
        dirsToMount.push_back(std::make_unique<BindMount>("/boot/zipl"));

    dirsToMount.push_back(std::make_unique<PropagatedBindMount>("/proc"));
    dirsToMount.push_back(std::make_unique<PropagatedBindMount>("/sys"));

    if (BindMount{"/root"}.isMount())
        dirsToMount.push_back(std::make_unique<BindMount>("/root"));

    if (BindMount{"/boot/writable"}.isMount())
        dirsToMount.push_back(std::make_unique<BindMount>("/boot/writable"));

    std::vector<std::string> customDirs = config.getArray("BINDDIRS");
    for (auto it = customDirs.begin(); it != customDirs.end(); ++it) {
        if (fs::is_directory(*it))
            dirsToMount.push_back(std::make_unique<BindMount>(*it));
        else
            tulog.info("Not bind mounting directory '" + *it + "' as it doesn't exist.");
    }

    dirsToMount.push_back(std::make_unique<BindMount>(config.get("SNAPSHOTS_DIR")));

    for (auto it = dirsToMount.begin(); it != dirsToMount.end(); ++it) {
        it->get()->mount(bindDir);
    }

    dirsToMount.push_back(std::move(mntBind));
}

void Transaction::impl::addSupplements() {
    supplements = Supplements(bindDir);

    Mount mntVar{"/var"};
    if (mntVar.isMount()) {
        supplements.addDir(fs::path{"/var/tmp"});
        supplements.addLink(fs::path{"/run"}, fs::path{"/var/run"});
    }
    supplements.addLink(fs::path{"../../usr/lib/sysimage/rpm"}, fs::path{"/var/lib/rpm"});
    supplements.addFile(fs::path{"/run/netconfig"});
    supplements.addFile(fs::path{"/run/systemd/resolve/resolv.conf"});
    supplements.addFile(fs::path{"/run/systemd/resolve/stub-resolv.conf"});
    supplements.addDir(fs::path{"/var/spool"});
}

// Callback function for nftw to register all directories for inotify
int Transaction::impl::inotifyAdd(const char *pathname, const struct stat *sbuf, int type, struct FTW *ftwb) {
    if (!(type == FTW_D))
        return 0;
    std::vector<std::filesystem::path>::iterator it;
    for (it = inotifyExcludes.begin(); it != inotifyExcludes.end(); it++) {
        if (std::string(pathname).find(*it) == 0)
            return 0;
    }
    int num;
    if ((num = inotify_add_watch(inotifyFd, pathname, IN_MODIFY | IN_MOVE | IN_CREATE | IN_DELETE | IN_ATTRIB | IN_ONESHOT | IN_ONLYDIR | IN_DONT_FOLLOW)) == -1)
        tulog.info("WARNING: Cannot register inotify watch for ", pathname);
    else
        tulog.debug("Watching ", pathname, " with descriptor number ", num);
    return 0;
}

void Transaction::init(std::string base, std::optional<std::string> description) {
    TransactionalUpdate::Plugins plugins{nullptr, pImpl->keepIfError};
    plugins.run("init-pre", nullptr);

    if (base == "active")
        base = pImpl->snapshotMgr->getCurrent();
    else if (base == "default")
        base = pImpl->snapshotMgr->getDefault();
    if (!description)
        description = "Snapshot Update of #" + base;
    pImpl->snapshot = pImpl->snapshotMgr->create(base, description.value());

    tulog.info("Using snapshot " + base + " as base for new snapshot " + pImpl->snapshot->getUid() + ".");

    pImpl->snapMount();
    pImpl->addSupplements();
    if (pImpl->discardIfNoChange) {
        std::unique_ptr<Snapshot> prevSnap = pImpl->snapshotMgr->open(base);
        std::unique_ptr<Mount> oldEtc{new Mount{"/etc"}};
        oldEtc->setTabSource(prevSnap->getRoot() / "etc" / "fstab");
        if (oldEtc->isMount() && oldEtc->getFilesystem() == "overlay") {
            tulog.info("Can not merge back changes in /etc into old overlayfs system - ignoring 'discardIfNoChange'.");
        } else {
            // Flag file to indicate this snapshot was initialized with discard flag
            std::ofstream output(getRoot() / "discardIfNoChange");
            output << base;
            output.close();
        }
    }

    TransactionalUpdate::Plugins plugins_with_transaction{this, pImpl->keepIfError};
    plugins_with_transaction.run("init-post", nullptr);
}

void Transaction::resume(std::string id) {
    TransactionalUpdate::Plugins plugins{nullptr, pImpl->keepIfError};
    plugins.run("resume-pre", id);

    pImpl->snapshot = pImpl->snapshotMgr->open(id);
    if (! pImpl->snapshot->isInProgress()) {
        pImpl->snapshot.reset();
        throw std::invalid_argument{"Snapshot " + id + " is not an open transaction."};
    }
    pImpl->snapMount();
    pImpl->addSupplements();
    if (fs::exists(getRoot() / "discardIfNoChange")) {
        pImpl->discardIfNoChange = true;
    }

    TransactionalUpdate::Plugins plugins_with_transaction{this, pImpl->keepIfError};
    plugins_with_transaction.run("resume-post", nullptr);
}

void Transaction::setKeepIfError(bool keep) {
    pImpl->keepIfError = keep;
}

void Transaction::setDiscardIfUnchanged(bool discard) {
    pImpl->discardIfNoChange = discard;
}

int Transaction::impl::inotifyRead() {
    const size_t bufLen = sizeof(struct inotify_event) + NAME_MAX + 1;
    char buf[bufLen] __attribute__((aligned(8)));
    ssize_t numRead;
    int ret;

    struct pollfd pfd = {inotifyFd, POLLIN, 0};
    ret = (poll(&pfd, 1, 500));
    if (ret == -1) {
        throw std::runtime_error{"Polling inotify file descriptor failed: " + std::string(strerror(errno))};
    } else if (ret > 0) {
        numRead = read(inotifyFd, buf, bufLen);
        if (numRead == 0)
            throw std::runtime_error{"Read() from inotify fd returned 0!"};
        if (numRead == -1)
            throw std::runtime_error{"Reading from inotify fd failed: " + std::string(strerror(errno))};
        tulog.debug("inotify: Exiting after event on descriptor number ", ((struct inotify_event *)buf)->wd, " in ", ((struct inotify_event *)buf)->name);
    }
    return ret;
}

int Transaction::impl::runCommand(char* argv[], bool inChroot, std::string* output) {
    if (discardIfNoChange) {
        inotifyFd = inotify_init();
        if (inotifyFd == -1)
            throw std::runtime_error{"Couldn't initialize inotify."};

        // Recursively register all directories of the root file system
        inotifyExcludes = MountList::getList(snapshot->getRoot());

        // /usr is always part of the root fs, so never exclude it (e.g. on apply)
        auto itr = std::find(inotifyExcludes.begin(), inotifyExcludes.end(), (snapshot->getRoot() / "usr"));
        if (itr != inotifyExcludes.end()) inotifyExcludes.erase(itr);

        // On rw systems, /etc may be a separate mount after 'apply', though it's
        // also part of the root file system
        std::unique_ptr<Mount> mntEtc{new Mount{"/etc"}};
        mntEtc->setTabSource(snapshot->getRoot() / "etc" / "fstab");
        if (! mntEtc->isMount()) {
            auto itr = std::find(inotifyExcludes.begin(), inotifyExcludes.end(), (snapshot->getRoot() / "etc"));
            if (itr != inotifyExcludes.end()) inotifyExcludes.erase(itr);
        }

        nftw(snapshot->getRoot().c_str(), inotifyAdd, 20, FTW_MOUNT | FTW_PHYS);
    }

    std::string opts = "Executing `";
    int i = 0;
    while (argv[i]) {
        if (i > 0)
            opts.append(" ");
        opts.append(argv[i]);
        i++;
    }
    opts.append("`:");
    tulog.info(opts);

    int status = 1;
    int ret;
    int pipefd[2];

    ret = pipe(pipefd);
    if (ret < 0) {
        throw std::runtime_error{"Error opening pipe for command output: " + std::string(strerror(errno))};
    }

    pid_t pid = fork();
    if (pid < 0) {
        throw std::runtime_error{"fork() failed: " + std::string(strerror(errno))};
    } else if (pid == 0) {
        if (output != nullptr) {
            ret = dup2(pipefd[1], STDOUT_FILENO);
            if (ret < 0) {
                tulog.error("Redirecting stdout failed: " + std::string(strerror(errno)));
                _exit(errno);
            }
            ret = dup2(pipefd[1], STDERR_FILENO);
            if (ret < 0) {
                tulog.error("Redirecting stderr failed: " + std::string(strerror(errno)));
                _exit(errno);
            }
            ret = close(pipefd[0]);
            if (ret < 0) {
                tulog.error("Closing pipefd failed: " + std::string(strerror(errno)));
                _exit(errno);
            }
        }

        if (inChroot) {
            auto currentPathRel = std::filesystem::current_path().relative_path();
            if (!std::filesystem::exists(bindDir / currentPathRel) || chdir((bindDir / currentPathRel).c_str()) < 0) {
                if (chdir(bindDir.c_str()) < 0) {
                    tulog.info("Warning: Couldn't set working directory: ", std::string(strerror(errno)));
                }
            }
            if (chroot(bindDir.c_str()) < 0) {
                tulog.error("Chrooting to " + bindDir.native() + " failed: " + std::string(strerror(errno)));
                _exit(errno);
            }
            // Prevent mounts from within the chroot environment influence the tukit organized mounts
            if (unshare(CLONE_NEWNS) < 0) {
                tulog.error("Creating new mount namespace failed: " + std::string(strerror(errno)));
                _exit(errno);
            }
            if (mount("none", "/", NULL, MS_REC|MS_PRIVATE, NULL) < 0) {
                tulog.error("Setting private mount for command execution failed: " + std::string(strerror(errno)));
                _exit(errno);
            }
        }

        // Set indicator for RPM pre/post sections to detect whether we run in a
        // transactional update
        if (setenv("TRANSACTIONAL_UPDATE", "true", 1) < 0) {
            tulog.error("Setting environment variable TRANSACTIONAL_UPDATE failed: " + std::string(strerror(errno)));
            _exit(errno);
        }
        if (setenv("TRANSACTIONAL_UPDATE_ROOT", snapshot->getRoot().c_str(), 1)) {
            tulog.error("Setting environment variable TRANSACTIONAL_UPDATE_ROOT failed: " + std::string(strerror(errno)));
            _exit(errno);
        }

        if (execvp(argv[0], (char* const*)argv) < 0) {
            tulog.error("Calling " + std::string(argv[0]) + " failed: " + std::string(strerror(errno)));
            _exit(errno);
        }
        ret = -1;
    } else {
        ret = close(pipefd[1]);
        if (ret < 0) {
            throw std::runtime_error{"Closing pipefd failed: " + std::string(strerror(errno))};
        }
        if (output != nullptr) {
            char buffer[2048];
            ssize_t len;
            while((len = read(pipefd[0], buffer, 2048)) > 0) {
                output->append(buffer, len);
            }
        }

        this->pidCmd = pid;
        ret = waitpid(pid, &status, 0);
        this->pidCmd = 0;
        if (ret < 0) {
            throw std::runtime_error{"waitpid() failed: " + std::string(strerror(errno))};
        } else {
            if (WIFEXITED(status)) {
                ret = WEXITSTATUS(status);
                tulog.info("Application returned with exit status ", ret, ".");
            }
            if (WIFSIGNALED(status)) {
                ret = WTERMSIG(status);
                tulog.info("Application was terminated by signal ", ret, ".");
            }
        }
    }
    return ret;
}

int Transaction::execute(char* argv[], std::string* output) {
    TransactionalUpdate::Plugins plugins{this, pImpl->keepIfError};
    plugins.run("execute-pre", argv);
    int status = this->pImpl->runCommand(argv, true, output);
    plugins.run("execute-post", argv);
    return status;
}

int Transaction::callExt(char* argv[], std::string* output) {
    for (int i=0; argv[i] != nullptr; i++) {
        std::string s = std::string(argv[i]);
        std::string from = "{}";
        // replacing all {} by bindDir
        for(size_t pos = 0;
            (pos = s.find(from, pos)) != std::string::npos;
            pos += getRoot().string().length())
            s.replace(pos, from.size(), this->pImpl->bindDir);
        argv[i] = strdup(s.c_str());
    }

    TransactionalUpdate::Plugins plugins{this, pImpl->keepIfError};
    plugins.run("callExt-pre", argv);
    int status = this->pImpl->runCommand(argv, false, output);
    plugins.run("callExt-post", argv);
    return status;
}

void Transaction::sendSignal(int signal) {
    if (pImpl->pidCmd != 0) {
        if (kill(pImpl->pidCmd, signal) < 0) {
            throw std::runtime_error{"Could not send signal " + std::to_string(signal) + " to process " + std::to_string(pImpl->pidCmd) + ": " + std::string(strerror(errno))};
        }
    }
}

// A package can ask for a relabel, for example a selinux-policy update
// creates /etc/selinux/.autorelabel.  Relabel the root of the snapshot
// here, while it is still writable, instead of on the next boot: the
// boot would have to make the read-only snapshot writable again.
//
// The running kernel may not know the new types of the new policy yet.
// setfiles runs in setfiles_mac_t (mac_admin) and checks the labels
// against the new policy of the snapshot.  setfiles does not cross file
// systems, so it labels only the root subvolume, not /etc, /var or the
// other mounts.
//
// The marker /etc/selinux/.autorelabel-root-done tells the boot to
// relabel only the other file systems.
void Transaction::impl::relabelRoot() {
    if (is_selinux_enabled() <= 0)
        return;
    fs::path selinuxDir = bindDir / "etc" / "selinux";
    if (!fs::exists(selinuxDir / ".autorelabel"))
        return;

    std::string type = "targeted";
    std::ifstream config(selinuxDir / "config");
    for (std::string line; std::getline(config, line);) {
        if (line.rfind("SELINUXTYPE=", 0) == 0)
            type = line.substr(std::string("SELINUXTYPE=").length());
    }

    // The policy with the highest version
    fs::path policy;
    int version = -1;
    for (auto const& entry: fs::directory_iterator{selinuxDir / type / "policy"}) {
        std::string ext = entry.path().extension().string();
        if (entry.path().stem() != "policy" || ext.length() < 2)
            continue;
        try {
            int v = std::stoi(ext.substr(1));
            if (v > version) {
                version = v;
                policy = entry.path();
            }
        } catch (std::exception&) {}
    }
    if (policy.empty())
        throw std::runtime_error{"SELinux relabelling of the snapshot failed: no policy in " + (selinuxDir / type / "policy").native()};

    // Options in .autorelabel, for example "-F"
    std::string force;
    std::ifstream autorelabel(selinuxDir / ".autorelabel");
    autorelabel >> force;
    if (force.rfind("-", 0) != 0)
        force.clear();

    std::string fileContexts = (selinuxDir / type / "contexts" / "files" / "file_contexts").native();
    std::vector<std::string> args = {"/sbin/setfiles", "-T", "0", "-c", policy.native(), "-r", bindDir.native(), fileContexts, bindDir.native()};
    if (!force.empty())
        args.insert(args.begin() + 1, force);

    tulog.info("Relabelling the root of the snapshot with ", policy.native());
    pid_t childPid = fork();
    if (childPid < 0) {
        throw std::runtime_error{"Forking for SELinux relabelling failed: " + std::string(strerror(errno))};
    } else if (childPid == 0) {
        char* current = nullptr;
        if (getcon(&current) < 0) {
            tulog.error("SELinux: cannot get the current context: " + std::string(strerror(errno)));
            _exit(1);
        }
        context_t context = context_new(current);
        if (context == nullptr || context_type_set(context, "setfiles_mac_t") != 0 || setexeccon(context_str(context)) < 0) {
            tulog.error("SELinux: cannot run setfiles in setfiles_mac_t: " + std::string(strerror(errno)));
            _exit(1);
        }
        std::vector<char*> argv;
        for (auto& arg: args)
            argv.push_back(arg.data());
        argv.push_back(nullptr);
        execv(argv[0], argv.data());
        tulog.error("SELinux: cannot execute setfiles: " + std::string(strerror(errno)));
        _exit(1);
    } else {
        int status;
        waitpid(childPid, &status, 0);
        if ((WIFEXITED(status) && WEXITSTATUS(status) != 0) || WIFSIGNALED(status))
            throw std::runtime_error{"SELinux relabelling of the snapshot failed."};
    }

    std::ofstream marker(selinuxDir / ".autorelabel-root-done");
    if (!marker)
        throw std::runtime_error{"Cannot create " + (selinuxDir / ".autorelabel-root-done").native()};
}

void Transaction::impl::closeSnapshot(bool aborted) {
    bool toDelete = false;
    sync();
    if (discardIfNoChange &&
            ((inotifyFd != 0 && inotifyRead() == 0) ||
            (inotifyFd == 0 && fs::exists(snapshot->getRoot() / "discardIfNoChange")))) {
        tulog.info("No changes to the root file system - discarding snapshot.");

        // Even if the snapshot itself does not contain any changes, /etc may do so. If the new snapshot is a
        // direct descendant of the currently running system, then merge the changes back into the currently
        // running system directly and delete the snapshot. Otherwise merge it back into the previous overlay
        // (using rsync instead of a plain copy to preserve xattrs).
        std::unique_ptr<Mount> mntEtc{new Mount{"/etc"}};
        std::string current = snapshotMgr->getCurrent();
        mntEtc->setTabSource(snapshotMgr->open(current)->getRoot() / "etc" / "fstab");
        if (mntEtc->isMount()) {
            std::filesystem::path targetRoot = "/";
            std::string base;

            std::ifstream input(snapshot->getRoot() / "discardIfNoChange");
            input >> base;
            input.close();

            if (current == base) {
                tulog.info("Merging changes in /etc into the running system.");
            } else {
                tulog.info("Merging changes in /etc into the previous snapshot.");
                targetRoot = snapshotMgr->open(base)->getRoot();
            }
            Util::exec("rsync --archive --inplace --xattrs --acls --exclude 'fstab' --exclude 'etc.syncpoint' --delete --quiet '" + bindDir.native() + "/etc/' " + targetRoot.native() + "/etc");
        }

        TransactionalUpdate::Plugins plugins_without_transaction{nullptr, keepIfError};
        plugins_without_transaction.run("finalize-post", snapshot->getUid() + " " + "discarded");
        toDelete = true;
    }
    if (fs::exists(snapshot->getRoot() / "discardIfNoChange")) {
        fs::remove(snapshot->getRoot() / "discardIfNoChange");
    }

    // Update /usr timestamp to support system offline update mechanism
    if (utime((snapshot->getRoot() / "usr").c_str(), nullptr) != 0)
        throw std::runtime_error{"Updating /usr timestamp failed: " + std::string(strerror(errno))};

    if (! aborted && ! toDelete) {
        snapshot->close();
    }
    supplements.cleanup();
    dirsToMount.clear();

    Mount rootfs{"/"};
    rootfs.setTabSource(snapshot->getRoot() / "etc" / "fstab");
    try {
        if (! rootfs.getOption("ro").empty()) {
            snapshot->setReadOnly(true);
        }
    } catch (std::range_error) {}
    if (! aborted && ! toDelete) {
        snapshot->setDefault();
        tulog.info("New default snapshot is #" + snapshot->getUid() + " (" + std::string(snapshot->getRoot()) + ").");
    }
    if (toDelete) {
        snapshot->abort();
    }
}

void Transaction::finalize() {
    TransactionalUpdate::Plugins plugins{this, pImpl->keepIfError};
    plugins.run("finalize-pre", nullptr);

    StateStore state{};
    std::string id = pImpl->snapshot->getUid();
    state.remove("UNUSED_SNAPSHOTS", pImpl->snapshotMgr->getCurrent());
    state.add("UNUSED_SNAPSHOTS", id);
    state.add("LAST_WORKING_SNAPSHOTS", pImpl->snapshotMgr->getCurrent());
    state.persist(pImpl->snapshot->getRoot());

    this->pImpl->relabelRoot();
    this->pImpl->closeSnapshot();

    pImpl->snapshot.reset();

    TransactionalUpdate::Plugins plugins_without_transaction{nullptr, pImpl->keepIfError};
    plugins_without_transaction.run("finalize-post", id);
}

void Transaction::keep() {
    TransactionalUpdate::Plugins plugins{this, pImpl->keepIfError};
    plugins.run("keep-pre", nullptr);

    sync();
    if (fs::exists(pImpl->snapshot->getRoot() / "discardIfNoChange") && (inotifyFd != 0 && pImpl->inotifyRead() > 0)) {
        tulog.debug("Snapshot was changed, removing discard flagfile.");
        fs::remove(pImpl->snapshot->getRoot() / "discardIfNoChange");
    }
    pImpl->supplements.cleanup();
    std::string id = pImpl->snapshot->getUid();
    pImpl->snapshot.reset();

    TransactionalUpdate::Plugins plugins_without_transaction{nullptr, pImpl->keepIfError};
    plugins_without_transaction.run("keep-post", id);
}
