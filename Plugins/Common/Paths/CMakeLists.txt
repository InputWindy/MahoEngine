# Maho2 Paths, copyright (c) 2026 InputWindy. See LICENSE.Maho2.txt.
maho_add_common_interface(Paths)
maho_add_plugin(NAME MahoPaths MODULE Paths DEFAULT
                SOURCES Private/PathsModule.cpp PRIVATE_DEPS Maho::Paths)
