# Copyright (c) 2026 Maho Engine contributors.
maho_add_plugin(NAME MahoWorldPartition MODULE WorldPartition DEFAULT
                SOURCES
                    DataLayerEvaluator.cpp
                    SpatialHash.cpp
                    StreamingStateMachine.cpp
                    WorldPartitionService.cpp
                    WorldPartitionModule.cpp
                PRIVATE_DEPS Maho::WorldPartition)
