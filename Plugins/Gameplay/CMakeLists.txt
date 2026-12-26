# Copyright (c) 2026 Maho Engine contributors.
add_subdirectory(ECS)
add_subdirectory(GameplayFramework)

# Contracts are available to other hosts even when no Gameplay world is selected.
foreach(backend IN ITEMS SpatialAccel SpatialLease WorldPartition)
    add_subdirectory(Features/SceneFeature/Backends/${backend})
endforeach()
foreach(backend IN ITEMS Physics Navigation AI Animation)
    add_subdirectory(Features/${backend}Feature/Backends/${backend})
endforeach()
maho_optional_plugin(Audio Features/AudioFeature/Backends Maho::Asset)
add_subdirectory(Features/ScriptFeature/Backends)

# Consumers link only the presets that they explicitly use.
foreach(domain IN ITEMS Scene Physics Navigation AI Animation Audio Script)
    add_subdirectory(Components/${domain}Component)
    add_subdirectory(Features/${domain}Feature)
endforeach()
