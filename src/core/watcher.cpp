#include "watcher.h"

#include <QSocketNotifier>
#include <QTimer>

#include <sys/types.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <cstring>
#include <unistd.h>

namespace storm {

SystemWatcher::SystemWatcher(QObject *parent) : QObject(parent)
{
    connectDevd();

    // EVFILT_FS fires on mount and unmount, which devd does not report.
    kq_ = kqueue();
    if (kq_ >= 0) {
        struct kevent ev;
        EV_SET(&ev, 0, EVFILT_FS, EV_ADD, 0, 0, nullptr);
        if (kevent(kq_, &ev, 1, nullptr, 0, nullptr) == 0) {
            auto *n = new QSocketNotifier(kq_, QSocketNotifier::Read, this);
            connect(n, &QSocketNotifier::activated, this, [this] {
                struct kevent out[8];
                struct timespec zero = {0, 0};
                if (kevent(kq_, nullptr, 0, out, 8, &zero) > 0)
                    emit changed();
            });
        }
    }
}

SystemWatcher::~SystemWatcher()
{
    closeDevd();
    if (kq_ >= 0)
        ::close(kq_);
}

void SystemWatcher::closeDevd()
{
    delete devdNotifier_;
    devdNotifier_ = nullptr;
    if (devd_ >= 0)
        ::close(devd_);
    devd_ = -1;
}

void SystemWatcher::connectDevd()
{
    devd_ = ::socket(PF_LOCAL, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    struct sockaddr_un sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    std::strncpy(sa.sun_path, "/var/run/devd.seqpacket.pipe", sizeof(sa.sun_path) - 1);
    if (devd_ < 0 || ::connect(devd_, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa)) != 0) {
        closeDevd();
        QTimer::singleShot(10000, this, &SystemWatcher::connectDevd);
        return;
    }
    devdNotifier_ = new QSocketNotifier(devd_, QSocketNotifier::Read, this);
    connect(devdNotifier_, &QSocketNotifier::activated, this, [this] {
        char buf[8192];
        bool relevant = false;
        for (;;) {
            const ssize_t n = ::recv(devd_, buf, sizeof(buf) - 1, 0);
            if (n > 0) {
                buf[n] = '\0';
                for (const char *sys : {"system=DEVFS", "system=GEOM", "system=ZFS", "system=CAM", "system=USB"})
                    relevant = relevant || std::strstr(buf, sys) != nullptr;
                continue;
            }
            if (n == 0 || (errno != EAGAIN && errno != EINTR)) {  // devd went away
                closeDevd();
                QTimer::singleShot(5000, this, &SystemWatcher::connectDevd);
            }
            break;
        }
        if (relevant)
            emit changed();
    });
}

}  // namespace storm
