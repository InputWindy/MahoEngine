# Maho2 Name, copyright (c) 2026 InputWindy. See LICENSE.Maho2.txt.
maho_add_common_interface(Name)
maho_add_plugin(NAME MahoName MODULE Name DEFAULT
                SOURCES Private/NameModule.cpp PRIVATE_DEPS Maho::Name)
