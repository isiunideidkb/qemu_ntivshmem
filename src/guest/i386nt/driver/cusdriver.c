/* cusdriver.c -- WDM FDO, x86, mixed GNU/MSVC C23 pipeline.
 *
 * Locking: g_mutex acquired/released within each dispatch on the same
 * thread.  Single-opener is the atomic g_is_occupied.  Each IOCTL owns a
 * dedicated KMUTEX.  Log uses a KMUTEX (not FAST_MUTEX): Zw* is PASSIVE.
 */

//stdcall for default

//todo improve cus_handle_interrupt_callback

#pragma gcc diagnostic push
#pragma clang diagnostic ignored "-Wignored-pragma-intrinsic"
#pragma clang diagnostic ignored "-Wmicrosoft-enum-forward-reference"
#pragma clang diagnostic ignored "-Wvisibility"
#pragma clang diagnostic ignored "-Wmicrosoft-anon-tag"
#pragma clang diagnostic ignored "-Wvla"
#pragma clang diagnostic ignored "-Wgnu-folding-constant"
#pragma clang diagnostic ignored "-Wpragma-pack"
#pragma clang diagnostic ignored "-Wnonportable-include-path"
#include <ntddk.h>
#include <stdarg.h>
#include <wdm.h>
#pragma gcc diagnostic pop

#define CUS_PCI_CMD_MEM 0x0002u

/* BAR2 length comes ONLY from its sizing probe.  BAR0/BAR4 are fixed
 * 8-byte register spans; their config dwords ARE physical addresses. */
#define CUS_REG_BAR_LEN 8u

/* IOCTL ABI: all METHOD_BUFFERED, synchronous.  Unknown codes rejected.
 * MONITOR_WAIT_Z/O : reserved numbers, no handler in this TU.
 */
#define IOCTL_CUS_GET_USER_BASE \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_CUS_PHYSICAL_ADDR \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_CUS_MONITOR_WAIT_Z \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_CUS_MONITOR_WAIT_O \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* PHYSICAL_ADDR request: user VA + user-specified span.  The MDL is built
 * over exactly that span and probe-locked nonpaged.  Nothing else. */
 /* System Buffered 8 byte(NO PTR!) */
typedef struct _CUS_PHYS_ADDR_REQUEST {
  unsigned long user_va;
  unsigned long length;
} CUS_PHYS_ADDR_REQUEST;

extern void __cdecl correct_cache(void);

typedef struct _CUS_DEVICE_EXTENSION {
  PDEVICE_OBJECT Self;
  PDEVICE_OBJECT LowerDevice;
  PDEVICE_OBJECT Pdo;
} CUS_DEVICE_EXTENSION, *PCUS_DEVICE_EXTENSION;

static KMUTEX g_mutex;
static volatile LONG g_is_occupied = 0;

static volatile PVOID g_bar2_base_addr = NULL;
static volatile PVOID g_bar2_user_addr = NULL;
static ULONG g_bar2_length = 0;                  /* BAR2-exclusive, from probe */
static volatile PVOID g_bar0_base_addr = NULL;   /* RO status, read after IRQ */
static volatile PVOID g_bar4_base_addr = NULL;   /* WO ack, write 0 after IRQ */
static PMDL g_cus_mdl = NULL;
static PKINTERRUPT g_intr_obj = NULL;

static KMUTEX g_ioctl_user_base_mutex;
static KMUTEX g_ioctl_phys_addr_mutex;
static KMUTEX g_log_mutex;
static BOOLEAN g_log_mutex_init = FALSE;

VOID __cdecl cus_log(const char* fmt, ...) asm("_cus_log");

static NTSTATUS cus_complete(PIRP irp, NTSTATUS status, ULONG_PTR info) {
  irp->IoStatus.Status = status;
  irp->IoStatus.Information = info;
  IoCompleteRequest(irp, IO_NO_INCREMENT);
  return status;
}

/* Kernel-safe formatter: %x %X %u %d %p %s %c %% */
static ULONG cus_format_string(char* buf, ULONG bufSize, const char* fmt,
                               va_list ap) {
  ULONG pos = 0;
  const char* p = fmt;
  if (bufSize == 0) return 0;

  while (*p != '\0' && pos + 1 < bufSize) {
    const char* s; ULONG v; LONG sv; ULONG uv; PVOID ptr; ULONG_PTR ptrv;
    const char* hex; char tmp[32]; int i; int c;

    if (*p != '%') { buf[pos++] = *p++; continue; }
    p++;
    if (*p == '%') { buf[pos++] = '%'; p++; }
    else if (*p == 's') {
      s = va_arg(ap, const char*); if (!s) s = "(null)";
      while (*s && pos + 1 < bufSize) buf[pos++] = *s++;
      p++;
    } else if (*p == 'x' || *p == 'X') {
      v = va_arg(ap, ULONG);
      hex = (*p == 'x') ? "0123456789abcdef" : "0123456789ABCDEF";
      i = 0; if (v == 0) tmp[i++] = '0';
      while (v && i < (int)sizeof(tmp)) { tmp[i++] = hex[v & 0xFu]; v >>= 4; }
      while (i > 0 && pos + 1 < bufSize) buf[pos++] = tmp[--i];
      p++;
    } else if (*p == 'u') {
      v = va_arg(ap, ULONG); i = 0; if (v == 0) tmp[i++] = '0';
      while (v && i < (int)sizeof(tmp)) { tmp[i++] = (char)('0' + v % 10u); v /= 10u; }
      while (i > 0 && pos + 1 < bufSize) buf[pos++] = tmp[--i];
      p++;
    } else if (*p == 'd') {
      sv = va_arg(ap, LONG); i = 0;
      if (sv < 0) { if (pos + 1 < bufSize) buf[pos++] = '-'; uv = (ULONG)(-(sv + 1)) + 1u; }
      else uv = (ULONG)sv;
      if (uv == 0) tmp[i++] = '0';
      while (uv && i < (int)sizeof(tmp)) { tmp[i++] = (char)('0' + uv % 10u); uv /= 10u; }
      while (i > 0 && pos + 1 < bufSize) buf[pos++] = tmp[--i];
      p++;
    } else if (*p == 'p') {
      ptr = va_arg(ap, PVOID); ptrv = (ULONG_PTR)ptr; i = 0;
      if (ptrv == 0) tmp[i++] = '0';
      while (ptrv && i < (int)sizeof(tmp)) { tmp[i++] = "0123456789abcdef"[ptrv & 0xFu]; ptrv >>= 4; }
      if (pos + 1 < bufSize) buf[pos++] = '0';
      if (pos + 1 < bufSize) buf[pos++] = 'x';
      while (i > 0 && pos + 1 < bufSize) buf[pos++] = tmp[--i];
      p++;
    } else if (*p == 'c') {
      c = va_arg(ap, int); if (pos + 1 < bufSize) buf[pos++] = (char)c; p++;
    } else {
      if (pos + 1 < bufSize) buf[pos++] = '%';
      if (*p && pos + 1 < bufSize) buf[pos++] = *p++;
    }
  }
  buf[pos] = '\0';
  return pos;
}

static VOID cus_log_init(VOID) {
  UNICODE_STRING path; OBJECT_ATTRIBUTES oa; IO_STATUS_BLOCK iosb;
  HANDLE hLog = NULL; NTSTATUS status;
  static const char banner[] = "=== CusDriver log ===\n";
  RtlInitUnicodeString(&path, L"\\??\\C:\\CusDriverLog.txt");
  InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
  status = ZwCreateFile(&hLog, FILE_ALL_ACCESS | SYNCHRONIZE, &oa, &iosb, NULL,
                        FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OVERWRITE_IF,
                        FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
  if (NT_SUCCESS(status) && hLog) {
    ZwWriteFile(hLog, NULL, NULL, NULL, &iosb, (PVOID)banner, (ULONG)(sizeof(banner) - 1), NULL, NULL);
    ZwClose(hLog);
  }
}

VOID __cdecl cus_log(const char* fmt, ...) {
  char buf[1024]; ULONG len; va_list ap; IO_STATUS_BLOCK iosb;
  UNICODE_STRING path; OBJECT_ATTRIBUTES oa; HANDLE hLog = NULL; NTSTATUS status;
  if (!g_log_mutex_init) return;

  va_start(ap, fmt);
  len = cus_format_string(buf, (ULONG)sizeof(buf), fmt, ap);
  va_end(ap);
  if (len + 1 < (ULONG)sizeof(buf)) buf[len++] = '\n';

  RtlInitUnicodeString(&path, L"\\??\\C:\\CusDriverLog.txt");
  InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
  KeWaitForSingleObject(&g_log_mutex, Executive, KernelMode, FALSE, NULL);
  status = ZwCreateFile(&hLog, FILE_APPEND_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
                        FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN_IF,
                        FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
  if (NT_SUCCESS(status) && hLog) {
    ZwWriteFile(hLog, NULL, NULL, NULL, &iosb, buf, len, NULL, NULL);
    ZwClose(hLog);
  }
  KeReleaseMutex(&g_log_mutex, FALSE);
}

/* Power IRPs must be forwarded or the power manager hangs (0x9F). */
[[gnu::stdcall]]
static NTSTATUS cus_power(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
  PCUS_DEVICE_EXTENSION ext = (PCUS_DEVICE_EXTENSION)DeviceObject->DeviceExtension;
  PoStartNextPowerIrp(Irp);
  IoSkipCurrentIrpStackLocation(Irp);
  return PoCallDriver(ext->LowerDevice, Irp);
}

[[gnu::stdcall]]
static NTSTATUS cus_system_control(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
  PCUS_DEVICE_EXTENSION ext = (PCUS_DEVICE_EXTENSION)DeviceObject->DeviceExtension;
  IoSkipCurrentIrpStackLocation(Irp);
  return IoCallDriver(ext->LowerDevice, Irp);
}

[[gnu::stdcall]]
static NTSTATUS cus_sync_complete([[maybe_unused]] PDEVICE_OBJECT DevObj,
                                  [[maybe_unused]] PIRP Irp, PVOID Context) {
  KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
  return STATUS_MORE_PROCESSING_REQUIRED;
}

/* Raw config IRP against the PDO; we own and free the IRP. */
static NTSTATUS cus_pci_config_access(PDEVICE_OBJECT Pdo, UCHAR minor,
                                      ULONG offset, PVOID buffer, ULONG length) {
  if (!Pdo || !buffer || length == 0) return STATUS_INVALID_PARAMETER;
  if (offset >= (ULONG)sizeof(PCI_COMMON_CONFIG) ||
      length > (ULONG)sizeof(PCI_COMMON_CONFIG) - offset)
    return STATUS_INVALID_PARAMETER;

  PIRP irp = IoAllocateIrp((CCHAR)Pdo->StackSize, FALSE);
  if (!irp) { cus_log("pci: IoAllocateIrp failed"); return STATUS_INSUFFICIENT_RESOURCES; }

  PIO_STACK_LOCATION stack = IoGetNextIrpStackLocation(irp);
  stack->MajorFunction = IRP_MJ_PNP;
  stack->MinorFunction = minor;
  stack->Parameters.ReadWriteConfig.WhichSpace = PCI_WHICHSPACE_CONFIG;
  stack->Parameters.ReadWriteConfig.Offset = offset;
  stack->Parameters.ReadWriteConfig.Length = length;
  stack->Parameters.ReadWriteConfig.Buffer = buffer;

  KEVENT event;
  KeInitializeEvent(&event, NotificationEvent, FALSE);
  IoSetCompletionRoutine(irp, cus_sync_complete, &event, TRUE, TRUE, TRUE);
  NTSTATUS status = IoCallDriver(Pdo, irp);
  if (status == STATUS_PENDING)
    KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
  status = irp->IoStatus.Status;
  IoFreeIrp(irp);
  return status;
}

static NTSTATUS cus_read_pci_config(PDEVICE_OBJECT Pdo, PPCI_COMMON_CONFIG cfg) {
  if (!cfg) return STATUS_INVALID_PARAMETER;
  return cus_pci_config_access(Pdo, IRP_MN_READ_CONFIG, 0, cfg, (ULONG)sizeof(PCI_COMMON_CONFIG));
}

static VOID cus_restore_bar2(PDEVICE_OBJECT Pdo, ULONG saved) {
  ULONG v = saved;
  NTSTATUS st = cus_pci_config_access(Pdo, IRP_MN_WRITE_CONFIG,
      (ULONG)FIELD_OFFSET(PCI_COMMON_CONFIG, u.type0.BaseAddresses[2]), &v, (ULONG)sizeof(ULONG));
  if (!NT_SUCCESS(st)) cus_log("bar2: restore failed %x", st);
}

/* Each unmap uses the SAME length as its map. */
static VOID cus_unmap_bars(VOID) {
  if (g_bar2_base_addr) { MmUnmapIoSpace(g_bar2_base_addr, g_bar2_length); g_bar2_base_addr = NULL; }
  if (g_bar0_base_addr) { MmUnmapIoSpace(g_bar0_base_addr, CUS_REG_BAR_LEN); g_bar0_base_addr = NULL; }
  if (g_bar4_base_addr) { MmUnmapIoSpace(g_bar4_base_addr, CUS_REG_BAR_LEN); g_bar4_base_addr = NULL; }
  g_bar2_length = 0;
}

/* BAR2 gets the sizing dance; BAR0/BAR4 dwords are taken directly as
 * physical addresses, fixed 8-byte spans, mapped together with BAR2. */
static NTSTATUS cus_read_and_map_bar2(PDEVICE_OBJECT Pdo) {
  if (!Pdo) return STATUS_INVALID_PARAMETER;
  ULONG bar2_off = (ULONG)FIELD_OFFSET(PCI_COMMON_CONFIG, u.type0.BaseAddresses[2]);

  PCI_COMMON_CONFIG cfg;
  RtlZeroMemory(&cfg, sizeof(cfg));
  NTSTATUS status = cus_read_pci_config(Pdo, &cfg);
  if (!NT_SUCCESS(status)) { cus_log("bar2: read config %x", status); return status; }

  if ((cfg.Command & CUS_PCI_CMD_MEM) == 0) { cus_log("bar2: MMIO decode off"); return STATUS_DEVICE_NOT_READY; }
  if ((cfg.HeaderType & 0x7Fu) != 0) { cus_log("bar2: not type0"); return STATUS_DEVICE_NOT_READY; }

  ULONG saved2 = cfg.u.type0.BaseAddresses[2];
  ULONG saved3 = cfg.u.type0.BaseAddresses[3];
  ULONG bar0_phys = cfg.u.type0.BaseAddresses[0]; /* RO status, read after IRQ */
  ULONG bar4_phys = cfg.u.type0.BaseAddresses[4]; /* WO ack, write 0 after IRQ */
  if (saved2 == 0) { cus_log("bar2: zero"); return STATUS_DEVICE_NOT_READY; }
  if (saved3 != 0) { cus_log("bar2: BAR3 nonzero"); return STATUS_DEVICE_NOT_READY; }
  if (saved2 & 1u) { cus_log("bar2: I/O BAR"); return STATUS_DEVICE_NOT_READY; }

  ULONG probe = 0xFFFFFFFFUL;
  status = cus_pci_config_access(Pdo, IRP_MN_WRITE_CONFIG, bar2_off, &probe, (ULONG)sizeof(ULONG));
  if (!NT_SUCCESS(status)) { cus_restore_bar2(Pdo, saved2); return status; }

  probe = 0;
  status = cus_pci_config_access(Pdo, IRP_MN_READ_CONFIG, bar2_off, &probe, (ULONG)sizeof(ULONG));
  if (!NT_SUCCESS(status)) { cus_restore_bar2(Pdo, saved2); return status; }

  ULONG length = (~(probe & 0xFFFFFFF0UL)) + 1UL; /* BAR2-exclusive */
  if (length == 0 || length == 0xFFFFFFFFUL || (length & (length - 1UL)) != 0) {
    cus_log("bar2: bad length %x", length);
    cus_restore_bar2(Pdo, saved2);
    return STATUS_DEVICE_NOT_READY;
  }

  status = cus_pci_config_access(Pdo, IRP_MN_WRITE_CONFIG, bar2_off, &saved2, (ULONG)sizeof(ULONG));
  if (!NT_SUCCESS(status)) { cus_log("bar2: restore %x", status); return status; }

  PHYSICAL_ADDRESS pa;
  pa.QuadPart = (ULONGLONG)(saved2 & 0xFFFFFFF0UL);
  PVOID mapped = MmMapIoSpace(pa, length, MmCached); /* MmCached per protocol */
  if (!mapped) { cus_log("bar2: MmMapIoSpace failed"); return STATUS_INSUFFICIENT_RESOURCES; }
  g_bar2_base_addr = mapped;
  g_bar2_length = length;

  /* BAR0/BAR4: raw dword IS the physical address, 8 bytes each. */
  PHYSICAL_ADDRESS pa0, pa4;
  pa0.QuadPart = (ULONGLONG)bar0_phys;
  pa4.QuadPart = (ULONGLONG)bar4_phys;
  g_bar0_base_addr = MmMapIoSpace(pa0, CUS_REG_BAR_LEN, MmNonCached);
  g_bar4_base_addr = MmMapIoSpace(pa4, CUS_REG_BAR_LEN, MmNonCached);
  if (!g_bar0_base_addr || !g_bar4_base_addr) {
    cus_log("bar0/bar4: MmMapIoSpace failed");
    cus_unmap_bars();
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  cus_log("bar2: mapped %p len=%x", mapped, length);
  return STATUS_SUCCESS;
}

/* MDL built for nonpaged pool, never probe-locked: IoFreeMdl is the whole
 * unlock.  Runs in the closing process context. */
static VOID cus_teardown_user_mapping(VOID) {
  if (g_cus_mdl) {
    if (g_bar2_user_addr) { MmUnmapLockedPages(g_bar2_user_addr, g_cus_mdl); g_bar2_user_addr = NULL; }
    IoFreeMdl(g_cus_mdl);
    g_cus_mdl = NULL;
  }
  g_bar2_user_addr = NULL;
}

[[gnu::stdcall]]
static NTSTATUS cus_create([[maybe_unused]] PDEVICE_OBJECT DeviceObject, PIRP Irp) {
  NTSTATUS status;
  PVOID user_addr = NULL;
  cus_log("Create: enter");
  KeWaitForSingleObject(&g_mutex, Executive, KernelMode, FALSE, NULL);

  if (InterlockedCompareExchange(&g_is_occupied, 1, 0) != 0) {
    status = STATUS_DEVICE_BUSY; goto out;
  }
  if (g_bar2_base_addr == NULL || g_bar2_length == 0) {
    g_is_occupied = 0; status = STATUS_INVALID_DEVICE_STATE; goto out;
  }

  g_cus_mdl = IoAllocateMdl((PVOID)g_bar2_base_addr, g_bar2_length, FALSE, FALSE, NULL);
  if (!g_cus_mdl) { g_is_occupied = 0; status = STATUS_INSUFFICIENT_RESOURCES; goto out; }

  MmBuildMdlForNonPagedPool(g_cus_mdl);
  __try {
    user_addr = MmMapLockedPagesSpecifyCache(g_cus_mdl, UserMode, MmCached, NULL, 0, NormalPagePriority);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    user_addr = NULL;
  }
  if (!user_addr) {
    IoFreeMdl(g_cus_mdl); g_cus_mdl = NULL; g_is_occupied = 0;
    status = STATUS_UNSUCCESSFUL; goto out;
  }
  g_bar2_user_addr = user_addr;
  cus_log("Create: user addr %p", user_addr);
  status = STATUS_SUCCESS;

out:
  KeReleaseMutex(&g_mutex, FALSE);
  return cus_complete(Irp, status, 0);
}

[[gnu::stdcall]]
static NTSTATUS cus_cleanup([[maybe_unused]] PDEVICE_OBJECT DeviceObject, PIRP Irp) {
  cus_log("Cleanup: enter");
  cus_teardown_user_mapping();
  return cus_complete(Irp, STATUS_SUCCESS, 0);
}

[[gnu::stdcall]]
static NTSTATUS cus_close([[maybe_unused]] PDEVICE_OBJECT DeviceObject, PIRP Irp) {
  cus_log("Close: enter");
  KeWaitForSingleObject(&g_mutex, Executive, KernelMode, FALSE, NULL);
  cus_teardown_user_mapping();
  g_is_occupied = 0;
  KeReleaseMutex(&g_mutex, FALSE);
  return cus_complete(Irp, STATUS_SUCCESS, 0);
}

static NTSTATUS cus_ioctl_get_user_base(PVOID buf, ULONG out_len, PULONG_PTR info) {
  KeWaitForSingleObject(&g_ioctl_user_base_mutex, Executive, KernelMode, FALSE, NULL);
  PVOID user_addr = (PVOID)g_bar2_user_addr;
  NTSTATUS status;
  if (out_len < (ULONG)sizeof(PVOID)) { status = STATUS_BUFFER_TOO_SMALL; *info = 0; }
  else if (!g_cus_mdl || !user_addr) { status = STATUS_INVALID_DEVICE_STATE; *info = 0; }
  else { *(PVOID*)buf = user_addr; *info = (ULONG_PTR)sizeof(PVOID); status = STATUS_SUCCESS; }
  KeReleaseMutex(&g_ioctl_user_base_mutex, FALSE);
  return status;
}

/* Lock the caller's span nonpaged.  MDL length = req.length, verbatim.
 * Result (system VA, or NULL on any failure) written back into the slot;
 * NTSTATUS stays SUCCESS.  On success MDL + pages stay locked forever. */
static NTSTATUS cus_ioctl_phys_addr(PVOID buf, ULONG in_len, ULONG out_len, PULONG_PTR info) {
  KeWaitForSingleObject(&g_ioctl_phys_addr_mutex, Executive, KernelMode, FALSE, NULL);
  PVOID result = NULL;
  *info = 0;

  if (in_len < (ULONG)sizeof(CUS_PHYS_ADDR_REQUEST) ||
      out_len < (ULONG)sizeof(unsigned long)) {
    KeReleaseMutex(&g_ioctl_phys_addr_mutex, FALSE);
    return STATUS_BUFFER_TOO_SMALL;
  }

  CUS_PHYS_ADDR_REQUEST req = *(CUS_PHYS_ADDR_REQUEST*)buf;

  if (req.user_va != 0 && req.length != 0) {
    PMDL mdl = IoAllocateMdl((PVOID)req.user_va, req.length, FALSE, FALSE, NULL);
    if (mdl) {
      BOOLEAN locked = FALSE;
      __try { MmProbeAndLockPages(mdl, UserMode, IoModifyAccess); locked = TRUE; }
      __except (EXCEPTION_EXECUTE_HANDLER) { locked = FALSE; }
      if (locked) {
        PVOID sys = NULL;
        __try { sys = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority); }
        __except (EXCEPTION_EXECUTE_HANDLER) { sys = NULL; }
        if (sys) result = sys;             /* kept locked, never unlocked */
        else { MmUnlockPages(mdl); IoFreeMdl(mdl); }
      } else IoFreeMdl(mdl);
    }
  }

  *(unsigned long*)buf = (unsigned long)result;
  *info = (ULONG_PTR)sizeof(unsigned long);
  KeReleaseMutex(&g_ioctl_phys_addr_mutex, FALSE);
  return STATUS_SUCCESS;
}

/* HANDS-OFF: hand-written ISR body lives here.  Do not generate code.
 * PKINTERRUPT is already a pointer; WDK has no bare KINTERRUPT typedef. */
static _Bool intr_is_occupied = false;
static _Bool __is_init = false;
static _Bool check_if_its_exists() {
   
}

static BOOLEAN cus_handle_interrupt_callback(PKINTERRUPT intr_obj, void* service_context) {
/*
  客户端编写指南 适用于Hacked qemu ivshmem-pci.h
  由于这个中断路由是多设备共享 并且中断的请求是同步的 我们需要
    判断是否有事件 因为中断是共用的 then
    处理者只能有一个人 所以需要有一个once_flag 用 intr_is_occupied 做一个atomic try_lock 失败的人离开

    一定要写设备完毕后在释放 intr_is_occupied 因为这最差情况会导致 重复出现 这无所谓 我们宁可重复出现也不愿意少 必须这个顺序 然后呢 在is_avail后做一个防止重复的即可
*/
  g_bar0_base_addr
  _Bool* _intr_is_occupied = &intr_is_occupied;
  unsigned int* is_avail = (unsigned int*)&g_bar4_base_addr;
  if(! (*is_avail))
    return 1;

  _Bool is_acquired = false;
  //acquire
  __asm__ volatile(
    "movl, $0,%%eax \n\t"
    "cmpxchgl $1,(%[is_occ]) \n\t"
    : "=@ccz"(is_acquired)
    : [is_occ]"r"(_intr_is_occupied)
    : "eax"
  );
  if(!is_acquired) {
    return 1;
  }
  unsigned long long* ptr = (unsigned long*)&g_bar0_base_addr;
  //release
  __asm__ volatile(
    "xchgb $0,(%[is_occ])"
    :
    : [is_occ]"r"(_intr_is_occupied)
    :
  );
  *is_avail = 1; //notify device
//  KeBugCheck(0x000000E2); //BSOD
  
  return 1;
}

/* Called on PnP start. */
static _Bool cus_register_interrupt(PIRP irp) {
  if (g_intr_obj) return 1;
  PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(irp);
  if (!stack) return 0;
  CM_RESOURCE_LIST* list = stack->Parameters.StartDevice.AllocatedResourcesTranslated;
  if (!list) { cus_log("irq: no translated resources"); return 0; }
  CM_PARTIAL_RESOURCE_LIST* partial = &list->List[0].PartialResourceList;
  if (partial->Count != 1) { cus_log("irq: partial count %u != 1", partial->Count); return 0; }
  CM_PARTIAL_RESOURCE_DESCRIPTOR* d = &partial->PartialDescriptors[0];
  if (d->Type != CmResourceTypeInterrupt) { cus_log("irq: not an interrupt descriptor"); return 0; }

  ULONG vector = d->u.Interrupt.Vector;
  KIRQL irql = (KIRQL)d->u.Interrupt.Level;
  auto affinity = d->u.Interrupt.Affinity;
  /* LevelSensitive = legacy INTx; Latched would be MSI. */
  NTSTATUS st = IoConnectInterrupt(&g_intr_obj, cus_handle_interrupt_callback,
                                   NULL, NULL, vector, irql, irql,
                                   LevelSensitive, TRUE, affinity, FALSE);
  if (!NT_SUCCESS(st)) { cus_log("irq: IoConnectInterrupt %x", st); g_intr_obj = NULL; return 0; }
  return 1;
}

/* Called on any PnP shutdown path.  Idempotent. */
static VOID cus_unregister_interrupt(VOID) {
  if (g_intr_obj) { IoDisconnectInterrupt(g_intr_obj); g_intr_obj = NULL; }
}

[[gnu::stdcall]]
static NTSTATUS cus_device_ioctl([[maybe_unused]] PDEVICE_OBJECT DeviceObject, PIRP Irp) {
  PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
  ULONG code = stack->Parameters.DeviceIoControl.IoControlCode;
  ULONG in_len = stack->Parameters.DeviceIoControl.InputBufferLength;
  ULONG out_len = stack->Parameters.DeviceIoControl.OutputBufferLength;
  PVOID buf = Irp->AssociatedIrp.SystemBuffer;
  ULONG_PTR info = 0;
  NTSTATUS status;

  cus_log("IoCtl: code=%x in=%u out=%u", code, in_len, out_len);
  if (!buf) status = STATUS_INVALID_PARAMETER;
  else switch (code) {
    case IOCTL_CUS_GET_USER_BASE: status = cus_ioctl_get_user_base(buf, out_len, &info); break;
    case IOCTL_CUS_PHYSICAL_ADDR: status = cus_ioctl_phys_addr(buf, in_len, out_len, &info); break;
    default: cus_log("IoCtl: unknown code"); status = STATUS_INVALID_DEVICE_REQUEST; break;
  }
  if (info > (ULONG_PTR)out_len) info = (ULONG_PTR)out_len;
  return cus_complete(Irp, status, info);
}

[[gnu::stdcall]]
static NTSTATUS cus_pnp(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
  PCUS_DEVICE_EXTENSION ext = (PCUS_DEVICE_EXTENSION)DeviceObject->DeviceExtension;
  PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
  NTSTATUS status;

  switch (stack->MinorFunction) {
    case IRP_MN_START_DEVICE: {
      KEVENT event;
      KeInitializeEvent(&event, NotificationEvent, FALSE);
      IoCopyCurrentIrpStackLocationToNext(Irp);
      IoSetCompletionRoutine(Irp, cus_sync_complete, &event, TRUE, TRUE, TRUE);
      status = IoCallDriver(ext->LowerDevice, Irp);
      if (status == STATUS_PENDING)
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
      status = Irp->IoStatus.Status;
      if (NT_SUCCESS(status)) {
        status = cus_read_and_map_bar2(ext->Pdo);
        if (NT_SUCCESS(status) && !cus_register_interrupt(Irp)) {
          cus_unmap_bars();
          status = STATUS_UNSUCCESSFUL;
        }
        if (!NT_SUCCESS(status)) cus_log("PnP: start failed %x", status);
      }
      return cus_complete(Irp, status, 0);
    }

    case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_QUERY_STOP_DEVICE:
      if (g_is_occupied != 0) {
        cus_log("PnP: query remove/stop rejected, open");
        return cus_complete(Irp, STATUS_UNSUCCESSFUL, 0);
      }
      IoSkipCurrentIrpStackLocation(Irp);
      return IoCallDriver(ext->LowerDevice, Irp);

    case IRP_MN_STOP_DEVICE:
      cus_unregister_interrupt();
      cus_unmap_bars();
      IoSkipCurrentIrpStackLocation(Irp);
      return IoCallDriver(ext->LowerDevice, Irp);

    case IRP_MN_REMOVE_DEVICE: {
      cus_unregister_interrupt();
      cus_unmap_bars();
      IoSkipCurrentIrpStackLocation(Irp);
      status = IoCallDriver(ext->LowerDevice, Irp);
      UNICODE_STRING sym;
      RtlInitUnicodeString(&sym, L"\\DosDevices\\CusDriver");
      IoDeleteSymbolicLink(&sym);
      IoDetachDevice(ext->LowerDevice);
      IoDeleteDevice(DeviceObject);
      return status;
    }

    case IRP_MN_SURPRISE_REMOVAL:
      cus_unregister_interrupt();
      cus_unmap_bars();
      IoSkipCurrentIrpStackLocation(Irp);
      return IoCallDriver(ext->LowerDevice, Irp);

    default:
      IoSkipCurrentIrpStackLocation(Irp);
      return IoCallDriver(ext->LowerDevice, Irp);
  }
}

[[gnu::stdcall]]
static NTSTATUS cus_unsupported([[maybe_unused]] PDEVICE_OBJECT DeviceObject, PIRP Irp) {
  return cus_complete(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

[[gnu::stdcall]]
NTSTATUS CusAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject) {
  KeInitializeMutex(&g_log_mutex, 0);
  g_log_mutex_init = TRUE;
  cus_log_init();

  correct_cache(); /* after log init, per protocol */
  cus_log("AddDevice: enter");

  UNICODE_STRING dev_name, sym_name;
  RtlInitUnicodeString(&dev_name, L"\\Device\\CusDriver");
  PDEVICE_OBJECT fdo = NULL;
  NTSTATUS status = IoCreateDevice(DriverObject, sizeof(CUS_DEVICE_EXTENSION),
                                   &dev_name, FILE_DEVICE_UNKNOWN, 0, FALSE, &fdo);
  if (!NT_SUCCESS(status)) { cus_log("AddDevice: IoCreateDevice %x", status); return status; }

  PCUS_DEVICE_EXTENSION ext = (PCUS_DEVICE_EXTENSION)fdo->DeviceExtension;
  RtlZeroMemory(ext, sizeof(*ext));
  ext->Self = fdo;
  ext->Pdo = PhysicalDeviceObject;
  ext->LowerDevice = IoAttachDeviceToDeviceStack(fdo, PhysicalDeviceObject);
  if (!ext->LowerDevice) { IoDeleteDevice(fdo); return STATUS_UNSUCCESSFUL; }

  RtlInitUnicodeString(&sym_name, L"\\DosDevices\\CusDriver");
  status = IoCreateSymbolicLink(&sym_name, &dev_name);
  if (!NT_SUCCESS(status)) {
    IoDetachDevice(ext->LowerDevice); IoDeleteDevice(fdo); return status;
  }
  fdo->Flags |= DO_POWER_PAGABLE;
  fdo->Flags &= ~DO_DEVICE_INITIALIZING;
  cus_log("AddDevice: ok");
  return STATUS_SUCCESS;
}

[[gnu::stdcall]]
VOID CusUnload([[maybe_unused]] PDRIVER_OBJECT DriverObject) {
  cus_log("Unload: enter");
  cus_unregister_interrupt();
  cus_unmap_bars();
}

[[gnu::stdcall]]
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, [[maybe_unused]] PUNICODE_STRING RegistryPath) {
  KeInitializeMutex(&g_mutex, 0);
  KeInitializeMutex(&g_ioctl_user_base_mutex, 0);
  KeInitializeMutex(&g_ioctl_phys_addr_mutex, 0);

  for (ULONG i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
    DriverObject->MajorFunction[i] = cus_unsupported;
  DriverObject->MajorFunction[IRP_MJ_CREATE] = cus_create;
  DriverObject->MajorFunction[IRP_MJ_CLEANUP] = cus_cleanup;
  DriverObject->MajorFunction[IRP_MJ_CLOSE] = cus_close;
  DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = cus_device_ioctl;
  DriverObject->MajorFunction[IRP_MJ_PNP] = cus_pnp;
  DriverObject->MajorFunction[IRP_MJ_POWER] = cus_power;
  DriverObject->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = cus_system_control;
  DriverObject->DriverExtension->AddDevice = CusAddDevice;
  DriverObject->DriverUnload = CusUnload;
  return STATUS_SUCCESS;
}
