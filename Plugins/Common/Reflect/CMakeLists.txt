# Maho2 Reflect, copyright (c) 2026 InputWindy. See LICENSE.Maho2.txt.
maho_add_common_interface(Reflect)
# The builder interns type identities in the resident runtime across DLLs.
target_link_libraries(MahoReflectInterface INTERFACE Maho::Runtime)
maho_add_plugin(NAME MahoReflect MODULE Reflect DEFAULT
                SOURCES Private/ReflectModule.cpp PRIVATE_DEPS Maho::Reflect Maho::Log)
