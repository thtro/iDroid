// SPDX-License-Identifier: GPL-3.0-or-later

// A memory entry made of a second mapping of private memory (vm_remap without copy) is
// that memory, not a copy of it. launchservicesd keeps a page of what its clients ask most
// (the front application, each application's information seed) in memory it allocated, maps
// it again read-only, makes an entry of that mapping and sends the entry to each client; it
// goes on writing through its first mapping. A client given a copy sees the page as it was
// when the entry was made, never changing.
#include <mach/mach.h>
#include <stdint.h>

#include "abi.h"

enum { kSize = 0x10000 };

static int prot_at(vm_address_t at) {
  vm_size_t size = 0;
  vm_region_basic_info_data_64_t info;
  mach_msg_type_number_t n = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t obj = MACH_PORT_NULL;
  kern_return_t kr =
      vm_region_64(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &n, &obj);
  return kr ? -kr : info.protection;
}

int main(void) {
  const mach_port_t task = mach_task_self();
  vm_address_t page = 0;
  REC("allocate", "%d", vm_allocate(task, &page, kSize, VM_FLAGS_ANYWHERE));
  volatile uint32_t* w = (volatile uint32_t*)page;
  w[0] = 100;
  w[kSize / 4 - 1] = 7;

  // The read-only second mapping, and an entry of it.
  vm_address_t ro = 0;
  vm_prot_t cur = 0, max = 0;
  REC("remap", "%d",
      vm_remap(task, &ro, kSize, 0, VM_FLAGS_ANYWHERE, task, page, FALSE, &cur, &max, VM_INHERIT_NONE));
  REC("protect", "%d", vm_protect(task, ro, kSize, TRUE, VM_PROT_READ));
  memory_object_size_t size = kSize;
  mach_port_t entry = MACH_PORT_NULL;
  REC("entry", "%d", mach_make_memory_entry_64(task, &size, ro, VM_PROT_READ, &entry, MACH_PORT_NULL));
  REC("entry size", "%#llx", (unsigned long long)size);

  // What a client maps of it.
  vm_address_t client = 0;
  REC("map", "%d",
      vm_map(task, &client, kSize, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE, VM_PROT_READ, VM_PROT_READ,
             VM_INHERIT_NONE));
  volatile const uint32_t* c = (volatile const uint32_t*)client;
  volatile const uint32_t* r = (volatile const uint32_t*)ro;
  REC("client sees the bytes", "%d", c[0] == 100 && c[kSize / 4 - 1] == 7);

  // Writes after the entry was made, through the first mapping.
  w[0] = 101;
  w[13] = 0x527;
  w[kSize / 4 - 1] = 8;
  REC("second mapping sees later writes", "%d", r[0] == 101 && r[13] == 0x527 && r[kSize / 4 - 1] == 8);
  REC("client sees later writes", "%d", c[0] == 101 && c[13] == 0x527 && c[kSize / 4 - 1] == 8);

  // Another client's entry, of another second mapping made later, is the same memory too.
  vm_address_t ro2 = 0;
  REC("remap again", "%d",
      vm_remap(task, &ro2, kSize, 0, VM_FLAGS_ANYWHERE, task, page, FALSE, &cur, &max, VM_INHERIT_NONE));
  size = kSize;
  mach_port_t entry2 = MACH_PORT_NULL;
  REC("entry again", "%d", mach_make_memory_entry_64(task, &size, ro2, VM_PROT_READ, &entry2, MACH_PORT_NULL));
  vm_address_t client2 = 0;
  REC("map again", "%d",
      vm_map(task, &client2, kSize, 0, VM_FLAGS_ANYWHERE, entry2, 0, FALSE, VM_PROT_READ, VM_PROT_READ,
             VM_INHERIT_NONE));
  w[0] = 102;
  volatile const uint32_t* c2 = (volatile const uint32_t*)client2;
  REC("both clients see the next write", "%d", c[0] == 102 && c2[0] == 102 && c2[13] == 0x527);

  // The second mappings go; the entries and what the clients map of them stay that memory.
  REC("deallocate the second mappings", "%d", vm_deallocate(task, ro, kSize) | vm_deallocate(task, ro2, kSize));
  w[1] = 0x1234;
  REC("clients see writes after the second mappings are gone", "%d", c[1] == 0x1234 && c2[1] == 0x1234);

  // The first mapping is still writable. (Not recorded: the second one's protection, which
  // vm_protect with set_maximum lowers on XNU and ikernel leaves as it was.)
  REC("first mapping prot", "%d", prot_at(page));
  ABI_END();
  return 0;
}
