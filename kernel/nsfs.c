/* setns(2) for namespace file descriptors opened from proc ns entries. */
#include "kernel/nsfs.h"
#include "kernel/sched.h"
#include "kernel/process.h"
#include "kernel/pidns.h"
#include "kernel/cgroup.h"
#include "fs/fs.h"
#include "errno.h"

int sys_setns(int fd, int nstype)
{
    if (fd < 0) return -EBADF;
    open_file_t *of = fs_get_file(fd);
    if (!of) return -EBADF;
    int type = 0; uint32_t id = 0; void *uts = NULL;
    if (!procfs_ns_file_info(of->file_private, &type, &id, &uts))
        return -EINVAL;
    if (nstype && nstype != type)
        return -EINVAL;
    /* Namespace entry requires privilege in the target namespace; we have
     * no per-user-namespace capability model yet, so root is required. */
    if (!task_capable(current, CAP_SYS_ADMIN))
        return -EPERM;
    if (type == CLONE_NEWPID && pidns_is_dead(id))
        return -EINVAL;

    nsproxy_unshare_current();
    if (!current->ns) return -ENOMEM;
    switch (type) {
    case CLONE_NEWUTS:
        if (!uts) return -EINVAL;
        nsproxy_set_uts(current, (uts_namespace_t *)uts);
        return 0;
    case CLONE_NEWIPC:
        current->ns->ipc_ns = id; return 0;
    case CLONE_NEWNS:
        current->ns->mnt_ns = id; return 0;
    case CLONE_NEWPID:
        current->ns->pid_ns = id; return 0;
    case CLONE_NEWNET:
        current->ns->net_ns = id; return 0;
    case CLONE_NEWUSER:
        current->ns->user_ns = id; return 0;
    case CLONE_NEWCGROUP:
        current->ns->cgroup_ns = id; return 0;
    }
    return -EINVAL;
}
