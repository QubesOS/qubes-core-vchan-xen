/*
 * The Qubes OS Project, http://www.qubes-os.org
 *
 * Copyright (C) 2010  Rafal Wojtczuk      <rafal@invisiblethingslab.com>
 * Copyright (C) 2013  Marek Marczykowski  <marmarek@invisiblethingslab.com>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 *
 */
#define XC_WANT_COMPAT_EVTCHN_API

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xenstore.h>
#include <xenctrl.h>
#include <poll.h>
#include "libvchan.h"
#include "libvchan_private.h"

#if defined(__linux__) && !defined(CONFIG_STUBDOM)
#define HAVE_EVTCHN_STATUS_IOCTL
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#if defined(__has_include) && __has_include(<xen/evtchn.h>)
#include <xen/evtchn.h>
#else
#include <xen/sys/evtchn.h>
#endif

#ifndef IOCTL_EVTCHN_STATUS
#define IOCTL_EVTCHN_STATUS \
    _IOC(_IOC_READ | _IOC_WRITE, 'E', 8, sizeof(struct ioctl_evtchn_status))
struct ioctl_evtchn_status {
    unsigned int dom;
    unsigned int port;
    unsigned int status;
};
#endif

/*
 * Only dom0 keeps opening libxenctrl (/dev/xen/privcmd) up front, so it can
 * still check XEN_DOMINF_dying. Other domains query event channel status
 * through /dev/xen/evtchn, which does not need privcmd access or
 * xen_privcmd.unrestricted.
 */
bool libvchan__use_xc_at_init(void) {
    char buf[64] = { 0 };
    ssize_t len;
    int fd;

    fd = open("/proc/xen/capabilities", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    len = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return len > 0 && strstr(buf, "control_d") != NULL;
}

/* returns -1 with errno ENOTTY if the kernel lacks IOCTL_EVTCHN_STATUS */
static int evtchn_fd_status(int fd, unsigned int dom, unsigned int port,
                            unsigned int *status) {
    struct ioctl_evtchn_status st = {
        .dom = dom,
        .port = port,
    };

    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (ioctl(fd, IOCTL_EVTCHN_STATUS, &st) < 0)
        return -1;
    *status = st.status;
    return 0;
}
#else
bool libvchan__use_xc_at_init(void) {
    return true;
}
#endif

/*
 * Outside dom0 libxenctrl is only a fallback for kernels without
 * IOCTL_EVTCHN_STATUS, so open it on first use.
 */
static xc_interface *get_xc_handle(libvchan_t *ctrl) {
    if (!ctrl->xc_handle && !ctrl->xc_open_tried) {
        ctrl->xc_open_tried = true;
        ctrl->xc_handle = xc_interface_open(NULL, NULL, 0);
    }
    return ctrl->xc_handle;
}

/* check if domain is still alive */
int libvchan__check_domain_alive(libvchan_t *ctrl, int dom) {
    xc_interface *xc_handle;
    struct evtchn_status evst;
#ifdef HAVE_XC_DOMAIN_GETINFO_SINGLE
    xc_domaininfo_t dominfo;
#else
    xc_dominfo_t dominfo;
#endif
    int ret;

#ifdef HAVE_EVTCHN_STATUS_IOCTL
    if (!ctrl->xc_handle) {
        int fd = ctrl->xenvchan ?
            libxenvchan_fd_for_select(ctrl->xenvchan) : ctrl->evtchn_fd;
        unsigned int status;

        /* same ESRCH vs EINVAL logic as the xc_evtchn_status() fallback
         * below; the kernel reports EINVAL (domain exists) as success */
        if (evtchn_fd_status(fd, dom, ~0U, &status) == 0)
            return 1;
        if (errno == ESRCH)
            return 0;
        if (errno != ENOTTY && errno != ENOSYS)
            return 1;
    }
#endif

    xc_handle = get_xc_handle(ctrl);
    if (!xc_handle)
        return 1;

    /* first try using domctl, more reliable but available in a privileged
     * domain only */
#ifdef HAVE_XC_DOMAIN_GETINFO_SINGLE
    ret = xc_domain_getinfo_single(xc_handle, dom, &dominfo);
    if (ret == 0)
        return !(dominfo.flags & XEN_DOMINF_dying);
#else
    ret = xc_domain_getinfo(xc_handle, dom, 1, &dominfo);
    if (ret == 1)
        return dominfo.domid == (uint32_t)dom && !dominfo.dying;
#endif
    else if (ret == -1 && errno == ESRCH)
        return 0;
    /* otherwise fallback to xc_evtchn_status method */

    evst.dom = dom;
    /* xc_evtchn_status will return different error depending on
     * existence of "source" domain:
     * ESRCH - domain don't exists
     * EINVAL/EPERM - domain exsts but port is invalid / cannot check
     * its status
     */
    evst.port = -1;

    ret = xc_evtchn_status(xc_handle, &evst);
    if (ret == -1 && errno == ESRCH) {
        return 0;
    }
    return 1;
}

int libvchan_write(libvchan_t *ctrl, const void *data, size_t size) {
    if (!ctrl->xenvchan) {
        errno = EAGAIN;
        return -1;
    }
    return libxenvchan_write(ctrl->xenvchan, (char*)data, size);
}

int libvchan_send(libvchan_t *ctrl, const void *data, size_t size) {
    if (!ctrl->xenvchan) {
        errno = EAGAIN;
        return -1;
    }
    return libxenvchan_send(ctrl->xenvchan, (char*)data, size);
}

int libvchan_read(libvchan_t *ctrl, void *data, size_t size) {
    if (!ctrl->xenvchan) {
        errno = EAGAIN;
        return -1;
    }
    return libxenvchan_read(ctrl->xenvchan, (char*)data, size);
}

void libvchan_set_blocking(libvchan_t *ctrl, bool blocking) {
    if (!ctrl->xenvchan)
        /* this API call doesn't have way to report errors */
        abort();
    ctrl->xenvchan->blocking = blocking;
}

int libvchan_recv(libvchan_t *ctrl, void *data, size_t size) {
    if (!ctrl->xenvchan) {
        errno = EAGAIN;
        return -1;
    }
    return libxenvchan_recv(ctrl->xenvchan, (char*)data, size);
}

int libvchan_wait(libvchan_t *ctrl) {
    int ret = -2; /* invalid, so can be distinguished from real
                     libxenvchan_wait return code */
    struct xs_handle *xs;

    if (!ctrl->xenvchan)
        return 0;

    if (ctrl->xenvchan->is_server && libxenvchan_is_open(ctrl->xenvchan) == 2) {
        /* In case of vchan server waiting for a client, we'll not receive any
         * notification if the remote domain dies before connecting. Because of
         * that, check periodically if remote domain is still alive while
         * waiting for a connection. Actually this doesn't cover all the cases
         * - if remote domain is still alive, but remote process dies before
         * connecting, we'll also not receive any notification. But this, in
         * most cases, can be solved by application using libvchan.
         *
         * During normal operation this shouldn't be long - in most cases vchan
         * client will connect almost instantly. So this sleep(10) loop will
         * not hurt. Alternativelly it could be implemented with
         * xs_watch("@releaseDomain"), but such approach will slow down most
         * common execution path (xs_open+xs_watch even if client connects
         * right away).
         */
        while (ret == -2 && libxenvchan_is_open(ctrl->xenvchan) == 2) {
            int vchan_fd = libxenvchan_fd_for_select(ctrl->xenvchan);
            struct pollfd fds[] = {
                { .fd = vchan_fd, .events = POLLIN, .revents = 0 },
            };
            switch (poll(fds, 1, 10000)) {
                case 0:
                    if (!libvchan__check_domain_alive(ctrl, ctrl->remote_domain))
                        return -1;
                    break;
                case 1:
                    /* break the loop */
                    ret = -1;
                    break;
                default:
                    if (errno == EINTR)
                        break;
                    perror("poll");
                    return -1;
            }
        }
    }
    ret = libxenvchan_wait(ctrl->xenvchan);
    if (ctrl->xs_path) {
        xs_transaction_t trans;
        char *xs_dir_path, *last_slash;
        char **dir_list;
        unsigned int dir_size;
        /* remove xenstore entry at first client connection */
        xs = xs_open(0);
        if (xs) {
            /* If xenstore connection failed just do not remove entries, but do
             * not abort whole function, especially still free the memory.
             *
             * If that was the last connection waiting to that domain,
             * remove the whole directory. Use transaction to avoid race
             * condition.
             */
            xs_dir_path = strdup(ctrl->xs_path);
            /* cut last directory component */
            last_slash = strrchr(xs_dir_path, '/');
            if (last_slash)
                *last_slash = '\0';
            do {
                trans = xs_transaction_start(xs);
                if (trans == XBT_NULL) {
                    perror("xs_transaction_start");
                    break;
                }
                xs_rm(xs, trans, ctrl->xs_path);
                dir_list = xs_directory(xs, trans, xs_dir_path, &dir_size);
                if (dir_list && dir_size == 0) {
                    /* that was the last entry, remove the whole directory */
                    xs_rm(xs, trans, xs_dir_path);
                }
                if (dir_list)
                    free(dir_list);
            } while (!xs_transaction_end(xs, trans, 0) && errno == EAGAIN);
            free(xs_dir_path);
            xs_close(xs);
        }
        free(ctrl->xs_path);
        ctrl->xs_path = NULL;
    }
    return ret;
}

void libvchan_close(libvchan_t *ctrl) {
    struct xs_handle *xs;

    if (ctrl->xenvchan)
        libxenvchan_close(ctrl->xenvchan);
    if (ctrl->xenvchan && ctrl->xs_path) {
        /* remove server xenstore entry in case of no client connected */
        xs = xs_open(0);
        if (xs) {
            /* if xenstore connection failed just do not remove entries, but do
             * not abort whole function, especially still free the memory
             */
            xs_rm(xs, 0, ctrl->xs_path);
            xs_close(xs);
        }
        free(ctrl->xs_path);
    }
    /* this releases watches too */
    if (ctrl->xs)
        xs_close(ctrl->xs);
    if (ctrl->evtchn_fd >= 0)
        close(ctrl->evtchn_fd);
    if (ctrl->xc_handle)
        xc_interface_close(ctrl->xc_handle);
    free(ctrl);
}

EVTCHN libvchan_fd_for_select(libvchan_t *ctrl) {
    if (!ctrl->xenvchan) {
        errno = EAGAIN;
        return -1;
    }
    return libxenvchan_fd_for_select(ctrl->xenvchan);
}

int libvchan_data_ready(libvchan_t *ctrl) {
    if (!ctrl->xenvchan)
        return 0;
    return libxenvchan_data_ready(ctrl->xenvchan);
}

int libvchan_buffer_space(libvchan_t *ctrl) {
    if (!ctrl->xenvchan)
        return 0;
    return libxenvchan_buffer_space(ctrl->xenvchan);
}

static int interdomain_status_to_state(libvchan_t *ctrl, int status) {
    if (status != EVTCHNSTAT_interdomain) {
        if (!ctrl->xenvchan->is_server)
            ctrl->xenvchan->ring->srv_live = 0;
        return VCHAN_DISCONNECTED;
    }
    return VCHAN_CONNECTED;
}

int libvchan_is_open(libvchan_t *ctrl) {
    int ret;
    struct evtchn_status evst;
    xc_interface *xc_handle;

    if (!ctrl->xenvchan)
        return VCHAN_WAITING;

    ret = libxenvchan_is_open(ctrl->xenvchan);
    if (ret == 2) {
        if (!libvchan__check_domain_alive(ctrl, ctrl->remote_domain))
            return VCHAN_DISCONNECTED;
        return VCHAN_WAITING;
    }
    if (!ret)
        return VCHAN_DISCONNECTED;
    /* slow check in case of domain destroy */
#ifdef HAVE_EVTCHN_STATUS_IOCTL
    if (!ctrl->xc_handle) {
        unsigned int status;

        if (evtchn_fd_status(libxenvchan_fd_for_select(ctrl->xenvchan),
                             DOMID_SELF, ctrl->xenvchan->event_port,
                             &status) == 0)
            return interdomain_status_to_state(ctrl, status);
        if (errno != ENOTTY && errno != ENOSYS) {
            perror("IOCTL_EVTCHN_STATUS");
            return VCHAN_DISCONNECTED;
        }
    }
#endif
    xc_handle = get_xc_handle(ctrl);
    /* Neither IOCTL_EVTCHN_STATUS nor hypercalls through privcmd are
     * available (old kernel without xen_privcmd.unrestricted, or no access
     * to privcmd). Rely on the ring flags only; an abruptly destroyed peer
     * will not be noticed here. */
    if (!xc_handle)
        return VCHAN_CONNECTED;
    evst.port = ctrl->xenvchan->event_port;
    evst.dom = DOMID_SELF;
    if (xc_evtchn_status(xc_handle, &evst)) {
        if (errno == EPERM)
            return VCHAN_CONNECTED;
        perror("xc_evtchn_status");
        return VCHAN_DISCONNECTED;
    }
    return interdomain_status_to_state(ctrl, evst.status);
}
