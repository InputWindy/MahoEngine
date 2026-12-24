# Gameplay / World mechanism plugins (v2 parallel-mechanism architecture).
# Engine world layer provides pure component-agnostic mechanisms only; concrete Scene / Transform /
# Hierarchy ECS components live on the project side (see `Samples/MinimalApp/SceneReference`).
add_subdirectory(WorldTypes)
add_subdirectory(ECS)
add_subdirectory(SpatialAccel)
add_subdirectory(WorldPartition)
add_subdirectory(SpatialLease)
add_subdirectory(Physics)
add_subdirectory(Navigation)
add_subdirectory(AI)
add_subdirectory(Animation)
add_subdirectory(GameplayFramework)

