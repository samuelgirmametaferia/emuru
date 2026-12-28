#include "include/Uefi.h"
#include "include/Protocol/GraphicsOutput.h"
#include "include/Protocol/LoadedImage.h"
#include "include/Protocol/SimpleFileSystem.h"
#include "include/Guid/FileInfo.h"
#include <stdint.h>
#include <stddef.h>
#define BOOT_INFO_MAGIC 0x53544C42 
extern void __attribute__((ms_abi)) kernel_main(void *boot_info);
void *memset(void *dest, int val, size_t len);
// Prints a debug stage number directly to the UEFI text console
void print_debug_marker(EFI_SYSTEM_TABLE *SystemTable, UINTN counter) {
    // UEFI strings must be wide-characters (16-bit), ending with null (0)
    CHAR16 string_buffer[3] = { L'0', L'\n', L'\0' };
    
    // Convert numbers 0-9 to their wide-char ASCII equivalents
    if (counter <= 9) {
        string_buffer[0] = L'0' + counter;
    } else if (counter == 10) {
        string_buffer[0] = L'A';
    } else {
        string_buffer[0] = L'?';
    }
    
    SystemTable->ConOut->OutputString(SystemTable->ConOut, string_buffer);
}

EFI_GUID gEfiGraphicsOutputProtocolGuid = { 
    0x9042a9de, 0x23dc, 0x4a38, 
    {0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a} 
};
EFI_GUID gEfiLoadedImageProtocolGuid = {
    0x5B1B31A1, 0x9562, 0x11D2,
    {0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}
};
EFI_GUID gEfiSimpleFileSystemProtocolGuid = {
    0x964e5b22, 0x6459, 0x11d2,
    {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}
};
EFI_GUID gEfiFileInfoGuid = {
    0x09576e92, 0x6d3f, 0x11d2,
    {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}
};

EFI_GUID gEfiAcpi20TableGuid = { 
    0x8868e871, 0xe4f1, 0x11d3, 
    {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81} 
};

// ACPI 1.0 RSDP, for firmware without the 2.0 table
EFI_GUID gEfiAcpi10TableGuid = {
    0xeb9d2d30, 0x2d88, 0x11d3,
    {0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d}
};

// Standalone function to compare two GUIDs
int CompareGuid(const EFI_GUID *Guid1, const EFI_GUID *Guid2) {
    if (Guid1->Data1 != Guid2->Data1) return 1;
    if (Guid1->Data2 != Guid2->Data2) return 1;
    if (Guid1->Data3 != Guid2->Data3) return 1;
    for (int i = 0; i < 8; i++) {
        if (Guid1->Data4[i] != Guid2->Data4[i]) return 1;
    }
    return 0; // GUIDs match
}

typedef struct {
    uint64_t base_addr;
    uint64_t size;
    uint32_t width;
    uint32_t height;
    uint32_t pixels_per_scanline;
    uint32_t pixel_format;
} framebuffer_t;

typedef struct {
    uint64_t map_addr;
    uint64_t map_size;
    uint64_t desc_size;
    uint32_t desc_version;
    uint64_t map_key;
} mmp_t;

typedef struct {
    uint32_t magic;
    framebuffer_t framebuffer;
    mmp_t mmp;
    uint64_t acpi_rsdp;
    uint64_t kernel_phys_base;
    uint64_t kernel_phys_size;
    uint64_t hhdm_offset;
    uint64_t system_package_addr;
    uint64_t system_package_size;
    uint64_t flags; // BOOT_FLAG_*
} boot_info_t;

// Keys pressed while the loader runs
#define BOOT_FLAG_CONSOLE 1   // 't': start the text console instead of the desktop
#define BOOT_FLAG_FULL_MODE 2 // 'h': keep the large display mode without a GPU

static uint32_t pci_read32(uint32_t address) {
    uint32_t value;
    __asm__ volatile ("outl %0, %1" : : "a"(address), "Nd"((uint16_t)0xCF8));
    __asm__ volatile ("inl %1, %0" : "=a"(value) : "Nd"((uint16_t)0xCFC));
    return value;
}

// The only 3D device the kernel drives. Without one, the CPU draws every pixel.
static int has_virtio_gpu(void) {
    for (uint32_t bus = 0; bus < 8; ++bus) {
        for (uint32_t slot = 0; slot < 32; ++slot) {
            for (uint32_t function = 0; function < 8; ++function) {
                uint32_t address = 0x80000000u | bus << 16 | slot << 11 | function << 8;
                if (pci_read32(address) == 0x10501AF4u) return 1;
            }
        }
    }
    return 0;
}

static uint64_t read_boot_keys(EFI_SYSTEM_TABLE *SystemTable) {
    uint64_t flags = 0;
    EFI_INPUT_KEY key;
    while (!EFI_ERROR(SystemTable->ConIn->ReadKeyStroke(SystemTable->ConIn, &key))) {
        if (key.UnicodeChar == L't' || key.UnicodeChar == L'T') flags |= BOOT_FLAG_CONSOLE;
        if (key.UnicodeChar == L'h' || key.UnicodeChar == L'H') flags |= BOOT_FLAG_FULL_MODE;
    }
    return flags;
}

EFI_STATUS get_framebuffer(EFI_SYSTEM_TABLE *SystemTable, framebuffer_t *framebuffer, int modest) {
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop;
    EFI_STATUS status = SystemTable->BootServices->LocateProtocol(&gEfiGraphicsOutputProtocolGuid, NULL, (void**)&gop);
    if (EFI_ERROR(status)) {
        return status;
    }

    // Prefer a fullscreen-friendly HD mode while keeping a bounded scanout,
    // or a smaller one when every pixel is the CPU's work. Firmware mode
    // discovery is authoritative; unsupported systems simply retain their
    // current GOP mode.
    UINT32 max_width = modest ? 1280 : 1920;
    UINT32 max_height = modest ? 800 : 1080;
    UINT32 best_mode = gop->Mode->Mode;
    UINT64 best_pixels =
        (UINT64)gop->Mode->Info->HorizontalResolution *
        (UINT64)gop->Mode->Info->VerticalResolution;
    // A current mode above the small limit gives way to any mode within it.
    if (modest && (gop->Mode->Info->HorizontalResolution > max_width
        || gop->Mode->Info->VerticalResolution > max_height)) {
        best_pixels = 0;
    }
    for (UINT32 mode = 0; mode < gop->Mode->MaxMode; ++mode) {
        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = NULL;
        UINTN info_size = 0;
        status = gop->QueryMode(gop, mode, &info_size, &info);
        if (!EFI_ERROR(status) && info != NULL
            && info->HorizontalResolution <= max_width
            && info->VerticalResolution <= max_height) {
            UINT64 pixels =
                (UINT64)info->HorizontalResolution *
                (UINT64)info->VerticalResolution;
            if (pixels > best_pixels) {
                best_pixels = pixels;
                best_mode = mode;
            }
        }
        if (info != NULL) SystemTable->BootServices->FreePool(info);
    }
    if (best_mode != gop->Mode->Mode) {
        status = gop->SetMode(gop, best_mode);
        if (EFI_ERROR(status)) return status;
    }

    framebuffer->width = gop->Mode->Info->HorizontalResolution;
    framebuffer->height = gop->Mode->Info->VerticalResolution;
    framebuffer->pixels_per_scanline = gop->Mode->Info->PixelsPerScanLine;
    framebuffer->pixel_format = gop->Mode->Info->PixelFormat;

    // Accelerated VirtIO-GPU firmware commonly exposes a BLT-only GOP. That
    // is a valid display mode, but it deliberately has no CPU-visible video
    // memory and reports FrameBufferBase == 0. Give the kernel a loader-owned
    // composition buffer in that case; its VirtIO driver will publish this
    // buffer through a resource-backed scanout immediately after startup.
    if (gop->Mode->FrameBufferBase == 0
        || gop->Mode->Info->PixelFormat == PixelBltOnly) {
        UINT64 buffer_size =
            (UINT64)framebuffer->width * (UINT64)framebuffer->height * 4ULL;
        EFI_PHYSICAL_ADDRESS buffer = 0;
        status = SystemTable->BootServices->AllocatePages(
            AllocateAnyPages,
            EfiLoaderData,
            EFI_SIZE_TO_PAGES(buffer_size),
            &buffer
        );
        if (EFI_ERROR(status)) return status;
        memset((void *)(UINTN)buffer, 0, (size_t)buffer_size);
        framebuffer->base_addr = (uint64_t)buffer;
        framebuffer->size = buffer_size;
        framebuffer->pixels_per_scanline = framebuffer->width;
        framebuffer->pixel_format = PixelBlueGreenRedReserved8BitPerColor;
    } else {
        framebuffer->base_addr = gop->Mode->FrameBufferBase;
        framebuffer->size = gop->Mode->FrameBufferSize;
    }

    return EFI_SUCCESS;
}

EFI_STATUS get_memory_map(EFI_SYSTEM_TABLE *SystemTable, mmp_t *mmp) {
    EFI_STATUS status;
    UINTN map_size = 0;
    EFI_MEMORY_DESCRIPTOR *map = NULL;
    UINTN map_key;
    UINTN desc_size;
    UINT32 desc_version;
    print_debug_marker(SystemTable, 3);
    // Get the size of the memory map
    status = SystemTable->BootServices->GetMemoryMap(&map_size, map, &map_key, &desc_size, &desc_version);
    if (status != EFI_BUFFER_TOO_SMALL) {
        return status;
    }

    print_debug_marker(SystemTable, 4);
    // Allocate memory for the memory map, including descriptor slack for the
    // allocation itself and firmware bookkeeping performed by the next call.
    map_size += (2 * desc_size);
    status = SystemTable->BootServices->AllocatePool(EfiLoaderData, map_size, (void**)&map);
    if (EFI_ERROR(status)) {
        return status;
    }
    print_debug_marker(SystemTable, 5);
    // Get the actual memory map
    print_debug_marker(SystemTable, 6);
    status = SystemTable->BootServices->GetMemoryMap(&map_size, map, &map_key, &desc_size, &desc_version);
    if (EFI_ERROR(status)) {
        print_debug_marker(SystemTable, 7);
        SystemTable->BootServices->FreePool(map);
        print_debug_marker(SystemTable, 8);
        return status;
    }

    mmp->map_addr = (uint64_t)map;
    mmp->map_size = map_size;
    mmp->desc_size = desc_size;
    mmp->desc_version = desc_version;
    mmp->map_key = map_key;
    return EFI_SUCCESS;
}

EFI_STATUS load_system_package(
    EFI_HANDLE ImageHandle,
    EFI_SYSTEM_TABLE *SystemTable,
    uint64_t *package_addr,
    uint64_t *package_size
) {
    EFI_LOADED_IMAGE_PROTOCOL *loaded_image = NULL;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *filesystem = NULL;
    EFI_FILE_PROTOCOL *root = NULL;
    EFI_FILE_PROTOCOL *file = NULL;
    EFI_FILE_INFO *info = NULL;
    VOID *contents = NULL;
    UINTN info_size = 0;
    UINTN read_size;
    EFI_STATUS status;
    CHAR16 path[] = L"\\EFI\\EMURU\\SYSTEM.PKG";

    *package_addr = 0;
    *package_size = 0;
    status = SystemTable->BootServices->HandleProtocol(
        ImageHandle,
        &gEfiLoadedImageProtocolGuid,
        (VOID **)&loaded_image
    );
    if (EFI_ERROR(status)) return status;
    status = SystemTable->BootServices->HandleProtocol(
        loaded_image->DeviceHandle,
        &gEfiSimpleFileSystemProtocolGuid,
        (VOID **)&filesystem
    );
    if (EFI_ERROR(status)) return status;
    status = filesystem->OpenVolume(filesystem, &root);
    if (EFI_ERROR(status)) return status;
    status = root->Open(root, &file, path, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(status)) {
        root->Close(root);
        return status;
    }
    status = file->GetInfo(file, &gEfiFileInfoGuid, &info_size, NULL);
    if (status != EFI_BUFFER_TOO_SMALL || info_size < sizeof(EFI_FILE_INFO)) goto cleanup;
    status = SystemTable->BootServices->AllocatePool(EfiLoaderData, info_size, (VOID **)&info);
    if (EFI_ERROR(status)) goto cleanup;
    status = file->GetInfo(file, &gEfiFileInfoGuid, &info_size, info);
    if (EFI_ERROR(status)) goto cleanup;
    if (info->FileSize < 64 || info->FileSize > (256ULL * 1024ULL * 1024ULL)) {
        status = EFI_BAD_BUFFER_SIZE;
        goto cleanup;
    }
    status = SystemTable->BootServices->AllocatePool(
        EfiLoaderData,
        (UINTN)info->FileSize,
        &contents
    );
    if (EFI_ERROR(status)) goto cleanup;
    read_size = (UINTN)info->FileSize;
    status = file->Read(file, &read_size, contents);
    if (EFI_ERROR(status) || read_size != (UINTN)info->FileSize) {
        if (!EFI_ERROR(status)) status = EFI_DEVICE_ERROR;
        SystemTable->BootServices->FreePool(contents);
        contents = NULL;
        goto cleanup;
    }
    *package_addr = (uint64_t)contents;
    *package_size = (uint64_t)read_size;

cleanup:
    if (info != NULL) SystemTable->BootServices->FreePool(info);
    if (file != NULL) file->Close(file);
    if (root != NULL) root->Close(root);
    return status;
}

EFI_STATUS get_acpi_rsdp(EFI_SYSTEM_TABLE *SystemTable, uint64_t *rsdp) {
    EFI_CONFIGURATION_TABLE *config_table = SystemTable->ConfigurationTable;
    for (UINTN i = 0; i < SystemTable->NumberOfTableEntries; i++) {
        if (CompareGuid(&config_table[i].VendorGuid, &gEfiAcpi20TableGuid) == 0 || 
            CompareGuid(&config_table[i].VendorGuid, &gEfiAcpi10TableGuid) == 0) {
            *rsdp = (uint64_t)config_table[i].VendorTable;
            return EFI_SUCCESS;
        }
    }
    return EFI_NOT_FOUND;
}

EFI_STATUS get_kernel_info(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable, uint64_t *kernel_phys_base, uint64_t *kernel_phys_size) {
    EFI_LOADED_IMAGE_PROTOCOL *loaded_image;
    EFI_STATUS status = SystemTable->BootServices->HandleProtocol(ImageHandle, &gEfiLoadedImageProtocolGuid, (void**)&loaded_image);
    if (EFI_ERROR(status)) {
        return status;
    }

    *kernel_phys_base = (uint64_t)loaded_image->ImageBase;
    *kernel_phys_size = (uint64_t)loaded_image->ImageSize;

    return EFI_SUCCESS;
}

EFI_STATUS prepare_boot_info(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable, boot_info_t *boot_info) {
    EFI_STATUS status;

    // Set the magic number
    boot_info->magic = BOOT_INFO_MAGIC;

    // Get ACPI RSDP address
    status = get_acpi_rsdp(SystemTable, &boot_info->acpi_rsdp);
    if (EFI_ERROR(status)) {
        return status;
    }

    status = load_system_package(
        ImageHandle,
        SystemTable,
        &boot_info->system_package_addr,
        &boot_info->system_package_size
    );
    if (EFI_ERROR(status)) {
        return status;
    }

    status = get_kernel_info(ImageHandle, SystemTable, &boot_info->kernel_phys_base, &boot_info->kernel_phys_size);
    if (EFI_ERROR(status)) {
        return status;
    }

    print_debug_marker(SystemTable, 7);

    // Get framebuffer information. This comes after the slow loading, so that
    // a key pressed at any time before here is seen.
    print_debug_marker(SystemTable, 1);
    boot_info->flags = read_boot_keys(SystemTable);
    int modest = !(boot_info->flags & BOOT_FLAG_FULL_MODE) && !has_virtio_gpu();
    status = get_framebuffer(SystemTable, &boot_info->framebuffer, modest);
    if (EFI_ERROR(status)) {
        return status;
    }

    // Configure a default Higher-Half Direct Map (HHDM) offset
    boot_info->hhdm_offset = 0xFFFF800000000000ULL;
    return EFI_SUCCESS;
}
// Minimal COM1 serial for post-ExitBootServices diagnostics (UEFI ConOut is dead)
static void boot_serial_byte(char c) {
    __asm__ volatile("outb %0, %1" : : "a"(c), "Nd"((unsigned short)0x3F8));
}

static void boot_serial_str(const char *s) {
    while (*s) {
        boot_serial_byte(*s++);
    }
}

EFI_STATUS EFIAPI efi_main(
    EFI_HANDLE ImageHandle, 
    EFI_SYSTEM_TABLE *SystemTable
){
    SystemTable->ConOut->OutputString(SystemTable->ConOut, L"Booting OS... Jumper ready.\n");
    
    boot_info_t boot_info = {0};
    EFI_STATUS status = prepare_boot_info(ImageHandle, SystemTable, &boot_info);
    
    if (EFI_ERROR(status)) {
        SystemTable->ConOut->OutputString(SystemTable->ConOut, L"Error: Boot info preparation failed!\n");
        for(;;);
    }

    print_debug_marker(SystemTable, 8);

    // Refresh memory map immediately before ExitBootServices (map_key goes stale easily)
    status = get_memory_map(SystemTable, &boot_info.mmp);
    if (EFI_ERROR(status)) {
        SystemTable->ConOut->OutputString(SystemTable->ConOut, L"Error: Final memory map fetch failed!\n");
        for(;;);
    }

    status = SystemTable->BootServices->ExitBootServices(ImageHandle, boot_info.mmp.map_key);
    if (EFI_ERROR(status)) {
        SystemTable->ConOut->OutputString(SystemTable->ConOut, L"Error: ExitBootServices failed!\n");
        for(;;);
    }

    boot_serial_str("\r\nBOOT: ExitBootServices OK, entering kernel\r\n");
    kernel_main(&boot_info);

    for(;;){
        __asm__ ("hlt");
    }
    return EFI_SUCCESS;
}
// memset/memcpy/memmove/memcmp come from Rust compiler_builtins (rep-string
// implementations). Do not define them here: byte loops would be linked into
// the whole kernel and slow every page clear and frame copy 8-16x.

// lld-link wants __chkstk. The UEFI stack is fully mapped: nothing to probe.
void __chkstk(void) {
    return;
}
// Freestanding MSVC C++ exception handler personality stub (.xdata reference)
// Since panic = "abort" is active, this function is never actually invoked at runtime.
int __CxxFrameHandler3(void *pExcept, void *pRN, void *pContext, void *pDC) {
    (void)pExcept;
    (void)pRN;
    (void)pContext;
    (void)pDC;
    return 0;
}
