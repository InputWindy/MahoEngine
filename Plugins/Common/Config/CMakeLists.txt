# Maho2 Config, copyright (c) 2026 InputWindy. See LICENSE.Maho2.txt.
maho_add_common_interface(Config)
maho_add_plugin(NAME MahoConfig MODULE Config DEFAULT
                SOURCES Private/ConfigModule.cpp PRIVATE_DEPS Maho::Config Maho::Paths Maho::VFS)
