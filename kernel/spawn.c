/* ============================================================================
 * Process Spawning - Create init process with proper memory management
 * ============================================================================ */

#include "kernel/exec.h"
#include "kernel/sched.h"
#include "cpu.h"
#include "kernel/process.h"
#include "paging.h"
#include "mm/buddy.h"
#include "mm/mm.h"
#include "mm/vma.h"
#include "fs/fs.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "bootinfo.h"

/* ============================================================================
 * Helper: Map user page
 * ============================================================================ */

static int map_user_page(task_struct_t *task, uint32_t vaddr, uint64_t phys,
                         uint32_t flags)
{
    /* Get page directory index (0-767 for user space) */
    uint32_t pdi = vaddr >> 22;
    
    if (pdi >= 768) {
        printk("[SPAWN] ERROR: Trying to map kernel space 0x%08x\n", vaddr);
        return -1;
    }
    
    return mmu_map_user(task, vaddr, phys, flags);
}

/* ============================================================================
 * Spawn Init Process
 * ============================================================================ */

int spawn_init(const char *path)
{
    
    /* Allocate task structure (from direct-mapped kernel memory) */
    task_struct_t *task = alloc_task();
    if (!task) {
        printk("[SPAWN] Failed to allocate task\n");
        return -1;
    }
    
    /* Set task properties */
    task->ppid = 0;
    strncpy(task->name, "init", sizeof(task->name) - 1);
    task->fs->cwd[0] = '/';
    task->fs->cwd[1] = '\0';
    task->fs->root[0] = '/';
    task->fs->root[1] = '\0';
    
    /* Init is root and the leader of its own session + process group. */
    task->uid  = task->euid = 0;
    task->suid = 0;
    task->gid  = task->egid = 0;
    task->sgid = 0;
    task->fsuid = 0;
    task->fsgid = 0;
    task->ngroups = 0;
    task->personality = 0;
    task->cleartid = 0;
    task->pgid = task->pid;
    task->sid  = task->pid;
    task->fs->umask = 0;
    task->itimer_remaining = 0;
    task->itimer_interval  = 0;
    task->uticks = 0;
    task->sticks = 0;

    /* Default resource limits. */
    for (int i = 0; i < RLIM_NLIMITS; i++) {
        task->rlimit_cur[i] = RLIM_INFINITY;
        task->rlimit_max[i] = RLIM_INFINITY;
    }
    task->rlimit_cur[RLIMIT_STACK]  = RLIM_DEFAULT_STACK;
    task->rlimit_max[RLIMIT_STACK]  = RLIM_DEFAULT_STACK;
    task->rlimit_cur[RLIMIT_AS]     = RLIM_DEFAULT_AS;
    task->rlimit_max[RLIMIT_AS]     = RLIM_DEFAULT_AS;
    task->rlimit_cur[RLIMIT_NOFILE] = RLIM_DEFAULT_NOFILE;
    task->rlimit_max[RLIMIT_NOFILE] = RLIM_DEFAULT_NOFILE;
    task->rlimit_cur[RLIMIT_NPROC]  = RLIM_DEFAULT_NPROC;
    task->rlimit_max[RLIMIT_NPROC]  = RLIM_DEFAULT_NPROC;
    task->rlimit_cur[RLIMIT_MEMLOCK] = 0;
    task->rlimit_max[RLIMIT_MEMLOCK] = 0;
    task->rlimit_cur[RLIMIT_SIGPENDING] = SIGQUEUE_MAX;
    task->rlimit_max[RLIMIT_SIGPENDING] = SIGQUEUE_MAX;
    task->rlimit_cur[RLIMIT_NICE] = 0;
    task->rlimit_max[RLIMIT_NICE] = 0;
    task->rlimit_cur[RLIMIT_RTPRIO] = 0;
    task->rlimit_max[RLIMIT_RTPRIO] = 0;
    
    /* Open binary file */
    int fd = fs_open(path, O_RDONLY, 0);
    if (fd < 0) {
        printk("[SPAWN] Failed to open file: %s\n", path);
        free_task(task);
        return -1;
    }
    
    /* Get file size */
    int file_size_tmp = fs_seek(fd, 0, SEEK_END);
    if (file_size_tmp <= 0) {
        printk("[SPAWN] Invalid file size: %d\n", file_size_tmp);
        fs_close(fd);
        free_task(task);
        return -1;
    }
    fs_seek(fd, 0, SEEK_SET);
    
    uint32_t file_size = (uint32_t)file_size_tmp;
    
    /* Pre-flight ELF format check. */
    if (exec_format_check(fd, file_size) < 0) {
        printk("[SPAWN] Not a loadable executable: %s\n", path);
        fs_close(fd);
        free_task(task);
        return -1;
    }
    
    /* Load the new ELF image.  The loader maps all
     * pages/segments and creates the code VMAs. */
    exec_image_t img;
    if (load_binary(task, fd, file_size, &img) < 0) {
        printk("[SPAWN] Failed to load image: %s\n", path);
        fs_close(fd);
        free_task(task);
        return -1;
    }
    fs_close(fd);
    
    /* Update memory regions */
    task->mm->code_start = img.code_start;
    task->mm->code_end   = img.code_end;
    task->mm->brk_start  = img.brk_start;
    task->mm->brk_end    = img.brk_start;
    
    /* Allocate two independent lowmem stack pages and a contiguous
     * temporary buffer used to build the initial user stack image. */
    uint32_t stack_vaddr = USER_STACK_TOP - 2 * PAGE_SIZE;
    void *stack_lo = page_alloc(PAGE_SIZE);
    void *stack_hi = page_alloc(PAGE_SIZE);
    void *stack_tmp = page_alloc(2 * PAGE_SIZE);
    if (!stack_lo || !stack_hi || !stack_tmp) {
        if (stack_lo) page_free(stack_lo);
        if (stack_hi) page_free(stack_hi);
        if (stack_tmp) page_free(stack_tmp);
        printk("[SPAWN] Failed to allocate stack pages\n");
        free_task(task);
        return -1;
    }

    uint32_t stack_pte_flags = 0x7;
    if (paging_nx_enabled())
        stack_pte_flags |= PTE_NX_FLAG;
    if (map_user_page(task, stack_vaddr, VIRT_TO_PHYS((uintptr_t)stack_lo),
                      stack_pte_flags) < 0) {
        page_free(stack_lo);
        page_free(stack_hi);
        page_free(stack_tmp);
        free_task(task);
        return -1;
    }
    if (map_user_page(task, stack_vaddr + PAGE_SIZE,
                      VIRT_TO_PHYS((uintptr_t)stack_hi),
                      stack_pte_flags) < 0) {
        mmu_unmap_user_range(task, stack_vaddr, stack_vaddr + PAGE_SIZE);
        page_free(stack_lo);
        page_free(stack_hi);
        page_free(stack_tmp);
        free_task(task);
        return -1;
    }
    
    /* Build the argc/argv/envp block for init: argv={"init"},
     * envp={"PATH=/bin","HOME=/",NULL}. */
    exec_strings_t argv = { 0 };
    exec_strings_t envp = { 0 };
    strcpy(argv.data, "init");
    argv.ptrs[0] = argv.data;
    argv.count = 1;
    argv.data_len = 5;
    
    strcpy(envp.data, "PATH=/bin");
    envp.ptrs[0] = envp.data;
    envp.count = 1;
    envp.data_len = 10;
    strcpy(envp.data + envp.data_len, "HOME=/");
    envp.ptrs[1] = envp.data + envp.data_len;
    envp.count = 2;
    envp.data_len += 7;

    /* CONSOLE=<console device chosen on the boot command line>. */
    {
        char *p = envp.data + envp.data_len;
        strcpy(p, "CONSOLE=");
        strcpy(p + 8, boot_console);
        envp.ptrs[2] = p;
        envp.count = 3;
        envp.data_len += (uint32_t)strlen(p) + 1;
    }
    
    uintptr_t user_esp = USER_STACK_TOP - 4;
    memset(stack_tmp, 0, 2 * PAGE_SIZE);
    if (setup_initial_stack(stack_tmp, stack_vaddr, &argv, &envp,
                            task, &img, &user_esp) < 0) {
        page_free(stack_tmp);
        printk("[SPAWN] Failed to build initial stack\n");
        free_task(task);
        return -1;
    }
    memcpy(stack_lo, stack_tmp, PAGE_SIZE);
    memcpy(stack_hi, (char *)stack_tmp + PAGE_SIZE, PAGE_SIZE);
    page_free(stack_tmp);
    
    /* Create VMAs for the loaded process.
     * The code VMAs (per segment / single flat region) were created by
     * load_binary(); here we only add the stack VMA. */
    
    /* Create stack VMA (read + write + grows down) */
    vma_t *stack_vma = vma_create(task->mm->stack_start, task->mm->stack_end,
                                   VM_READ | VM_WRITE | VM_GROWSDOWN, VMA_STACK);
    if (stack_vma) {
        vma_insert(task, stack_vma);
        task->mm->total_vm += stack_vma->vm_end - stack_vma->vm_start;
    }
    
    /* Set up initial kernel stack for this task.
     *
     * switch_to() does: popa, popfl, ret  (see kernel/context.s and
     * kernel/context.c).  The i386 code builds the popa/popfl frame + a
     * ring-3 IRET frame so first_entry_trampoline() can iret to init.
     */
    setup_first_stack(task, img.entry, user_esp, NULL);
    
    /* Set the ring-0 stack for ring3→ring0 transitions (TSS.esp0) */
    set_kernel_stack(task->kernel_stack + KERNEL_STACK_SIZE);
    
    /* Add to scheduler */
    task->state = TASK_READY;
    add_task(task);
    
    printk("[SPAWN] Init process created: PID %u, entry=0x%08x, CR3=0x%08x\n\n",
           task->pid, (uint32_t)img.entry, (uint32_t)mmu_get_pgd_phys(task));
    
    return 0;
}
