add_library(Particle STATIC
    Include/Particle/ParticleEmitter.h
    Include/Particle/ParticleModule.h
    Private/ParticleModule.cpp
    Private/ParticleRenderFeature.cpp
    Private/ParticleRenderFeature.h
    Private/ParticleSimulation.cpp
    Private/ParticleSimulation.h
)
add_library(RVX::Particle ALIAS Particle)

target_include_directories(Particle
    PUBLIC Include
    PRIVATE Private
)

target_link_libraries(Particle
    PUBLIC
        RVX::Core
        RVX::ModuleApi
        RVX::Scene
    PRIVATE
        RVX::Render
)

rvx_register_module_target(
    TARGET Particle
    MODULE Particle
    ALIASES RVX::Particle
)
