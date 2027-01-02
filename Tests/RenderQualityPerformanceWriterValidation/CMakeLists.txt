# Completion-owned host performance report writer tests. This directory is
# enabled only with the GFX24 qualification contract.
rvx_add_gtest(
    NAME RenderQualityPerformanceWriterValidation
    LANE unit
    SOURCES main.cpp
    LIBS RVX::SampleCommon
    TAGS subsystem.samples trait.contract suite.render-quality
    SUITE render-quality
    TIMEOUT 30
)
