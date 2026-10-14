//go:build darwin

package sysmem

/*
#include <mach/mach.h>
#include <mach/mach_host.h>

static int qm_read(unsigned long long *free, unsigned long long *avail) {
	vm_statistics64_data_t v;
	mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
	if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&v, &n) != KERN_SUCCESS) return -1;
	vm_size_t page;
	if (host_page_size(mach_host_self(), &page) != KERN_SUCCESS) return -1;
	*free = (unsigned long long)v.free_count * page;
	*avail = ((unsigned long long)v.free_count + v.inactive_count + v.speculative_count) * page;
	return 0;
}
*/
import "C"

import "errors"

func read() (free, avail int64, err error) {
	var f, a C.ulonglong
	if C.qm_read(&f, &a) != 0 {
		return 0, 0, errors.New("host_statistics64 failed")
	}
	return int64(f), int64(a), nil
}
