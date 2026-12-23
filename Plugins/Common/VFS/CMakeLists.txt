maho_add_common_interface(VFS)
maho_add_plugin(NAME MahoVFS MODULE VFS DEFAULT
    SOURCES Private/VFSModule.cpp Private/PakFormat.h
    PRIVATE_DEPS Maho::VFS Maho::Log)
