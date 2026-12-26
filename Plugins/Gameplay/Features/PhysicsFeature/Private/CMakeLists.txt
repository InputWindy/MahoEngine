# Copyright (c) 2026 Maho Engine contributors.
maho_add_plugin(NAME MahoPhysics MODULE Physics DEFAULT
                SOURCES Physics/PhysicsModule.cpp Physics/PhysicsWorld.cpp Physics/PhysicsCollision.cpp
                PRIVATE_DEPS Maho::Physics)
