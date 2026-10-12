on run argv
    if (count of argv) is not 2 then error "usage: create-emuru-utm.applescript <boot-iso> <system-disk>"
    set bootIso to POSIX file (item 1 of argv)
    set systemDisk to POSIX file (item 2 of argv)

    tell application "UTM"
        set emuruVm to missing value
        repeat with candidate in virtual machines
            if name of candidate is "Emuru GPU" then
                set emuruVm to candidate
                exit repeat
            end if
        end repeat

        if emuruVm is missing value then
            set emuruVm to make new virtual machine with properties {backend:qemu, configuration:{name:"Emuru GPU", architecture:"x86_64", drives:{{removable:true, source:bootIso}, {removable:false, source:systemDisk}}}}
        end if

        set emuruConfiguration to configuration of emuruVm
        set memory of emuruConfiguration to 4096
        set cpu cores of emuruConfiguration to 6
        set hypervisor of emuruConfiguration to false
        set directory share mode of emuruConfiguration to none
        set network interfaces of emuruConfiguration to {}
        set displays of emuruConfiguration to {{hardware:"virtio-gpu-gl-pci", dynamic resolution:false, native resolution:true, upscaling filter:linear, downscaling filter:linear}}
        set qemu additional arguments of emuruConfiguration to {{argument string:"-global"}, {argument string:"virtio-gpu-gl-pci.xres=1920"}, {argument string:"-global"}, {argument string:"virtio-gpu-gl-pci.yres=1080"}}

        set configuredDrives to drives of emuruConfiguration
        set opticalId to id of item 1 of configuredDrives
        set systemId to id of item 2 of configuredDrives
        -- Sources are imported when the VM is first created. Subsequent runs
        -- refresh the private images in-place, so keep the stable drive IDs
        -- instead of asking UTM to rename/import them again.
        set item 1 of configuredDrives to {id:opticalId, interface:IDE}
        set item 2 of configuredDrives to {id:systemId, interface:NVMe}
        set drives of emuruConfiguration to configuredDrives
        update configuration of emuruVm with emuruConfiguration
        return id of emuruVm
    end tell
end run
