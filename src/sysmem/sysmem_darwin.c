/* sysmem_darwin.c: free and available memory from the VM statistics. */
#if defined(__APPLE__)
#include "sysmem/internal.h"

#include <mach/mach.h>
#include <mach/mach_host.h>

int sysmem_read(int64_t *free_b, int64_t *avail_b, qerr *err)
{
	mach_port_t host = mach_host_self();
	vm_statistics64_data_t v;
	mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
	vm_size_t page;
	int ok = host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&v, &n) == KERN_SUCCESS &&
	         host_page_size(host, &page) == KERN_SUCCESS;
	mach_port_deallocate(mach_task_self(), host);
	if (!ok)
		return qerr_set(err, 0, "host_statistics64 failed");
	*free_b = (int64_t)((unsigned long long)v.free_count * page);
	*avail_b = (int64_t)(((unsigned long long)v.free_count + v.inactive_count + v.speculative_count) * page);
	return 0;
}
#endif
