# Maho2 Archive, copyright (c) 2026 InputWindy. See LICENSE.Maho2.txt.
maho_add_common_interface(Archive)
target_link_libraries(MahoArchiveInterface INTERFACE Maho::Reflect)
maho_add_plugin(NAME MahoArchive MODULE Archive DEFAULT
                SOURCES Private/ArchiveModule.cpp Private/BinaryCodec.h Private/JsonCodec.h
                PRIVATE_DEPS Maho::Archive Maho::Log)
