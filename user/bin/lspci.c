/* lspci - PCI devices discovered at boot. */
#include "cu.h"
#include <string.h>

static const char *class_name(unsigned c, unsigned s) {
    switch (c) {
    case 0: return "Unclassified";
    case 1: return s == 1 ? "IDE interface" : s == 6 ? "SATA controller" : s == 8 ? "NVMe controller" : "Mass storage";
    case 2: return "Network controller";
    case 3: return "Display controller";
    case 4: return "Multimedia controller";
    case 5: return "Memory controller";
    case 6: return s == 0 ? "Host bridge" : s == 1 ? "ISA bridge" : s == 4 ? "PCI bridge" : "Bridge";
    case 7: return "Communication controller";
    case 8: return "System peripheral";
    case 9: return "Input device";
    case 12: return s == 3 ? "USB controller" : "Serial bus controller";
    default: return "Device";
    }
}

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: lspci [--json]\n")) return 0;
    int json = argc > 1 && !strcmp(argv[1], "--json");
    static emuru_pci_info list[64];
    long n = emuru_system_pci(list, 64);
    if (n < 0) { cu_error("lspci", "PCI inventory unavailable"); return 1; }
    if (json) printf("[");
    for (long i = 0; i < n; ++i) {
        emuru_pci_info *d = &list[i];
        if (json)
            printf("%s\n  {\"slot\": \"%02x:%02x.%x\", \"vendor\": \"%04x\", \"device\": \"%04x\", \"class\": \"%s\"}",
                   i ? "," : "", d->bus, d->device, d->function, d->vendor_id, d->device_id, class_name(d->class_code, d->subclass));
        else
            printf("%02x:%02x.%x  %-22s [%04x:%04x]\n", d->bus, d->device, d->function,
                   class_name(d->class_code, d->subclass), d->vendor_id, d->device_id);
    }
    if (json) printf("\n]\n");
    return 0;
}
