rvx_add_gtest(
    NAME RenderQualityQualificationWriterValidation
    LANE unit
    SOURCES main.cpp
    LIBS RVX::SampleCommon
    TAGS subsystem.samples trait.contract suite.render-quality
    SUITE render-quality
    TIMEOUT 30
)
