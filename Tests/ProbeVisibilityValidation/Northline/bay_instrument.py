"""Northline Bay experiments run in a separate, locally linked DX12 host."""
import lamp
import descriptors


def replace(source, before, after):
    if source.count(before) != 1:
        raise ValueError(f"Missing or ambiguous Bay hook: {before[:80]}")
    return source.replace(before, after)


def trace_bindings(path, source):
    """Specialize the current shared implementation inside the private Bay TU.

    Bay links a replacement DiffuseGI object but the normal Render library
    still owns IncidentTrace. A distinct class avoids overriding that ABI.
    """
    trace = path.with_name("IncidentTrace.cpp")
    body = descriptors.transform(trace, trace.read_text(encoding="utf-8-sig"))
    header = trace.with_suffix(".h").read_text(encoding="utf-8-sig")
    declaration = header[header.index("    class IncidentTrace final"):].rstrip()
    body = body[body.index("namespace RVX\n{") + len("namespace RVX\n{"):].rstrip()
    if not declaration.endswith("};\n}") or not body.endswith("}\n}"):
        raise ValueError("Unexpected incident trace class or namespace")
    local = (declaration[:-1] + body[:-1]).replace("IncidentTrace", "BayIncidentTrace")
    if local.count("const IncidentScene& scene") != 4:
        raise ValueError("Unexpected shared incident trace signatures")
    local = local.replace("const IncidentScene& scene", "DiffuseGIFrame& scene")
    local = replace(local, "commands.DispatchRays({dispatch.table.Get(), scene.width, scene.height, 1});",
                    """if (!scene.bay.Dispatch(commands, dispatch.table.Get(), scene.width, scene.height))
            return fail("Bay trace timestamp unavailable");""")
    source = replace(source, "Ref<IncidentTrace> trace;", "Ref<BayIncidentTrace> trace;")
    source = replace(source, "MakeRef<IncidentTrace>(dispatch)", "MakeRef<BayIncidentTrace>(dispatch)")
    anchor = "    namespace\n    {\n        bool EnvironmentOnly("
    return replace(source, anchor, local + "\n" + anchor)


def coverage_bindings(path, source):
    """Read the same frame's GBuffer material slot through a graph-owned view."""
    if path.name == "RayTracingPipelines.cpp":
        anchor = "        bindings.AddBinding(782, RHIBindingType::StorageTexture, visibility);"
        return replace(source, anchor, anchor + """
    else
        bindings.AddBinding(782, RHIBindingType::SampledTexture, visibility);""")
    for before, after in (
        ("RGTextureHandle output{}, response{}", "RGTextureHandle material{}, output{}, response{}"),
        ("RGTextureViewHandle m_depth{}", "RGTextureViewHandle m_material{}, m_depth{}"),
        ("!lighting.worldNormal.IsValid()", "!lighting.materialIdentity.IsValid() || !lighting.worldNormal.IsValid()"),
        ("frame->normal=lighting.worldNormal;", "frame->normal=lighting.worldNormal; frame->material=lighting.materialIdentity;"),
        ("m_normal = read(scene.normal);", """m_normal = read(scene.normal);
        m_material = read(scene.material);"""),
        ("if (!depth || !normal || !response", """auto* material = context.GetTextureView(m_material);
        if (!material || !depth || !normal || !response"""),
        (".BindTexture(781, specular);", ".BindTexture(781, specular).BindTexture(782, material);"),
        ("sizeof(GIConstants) == 208", "sizeof(GIConstants) == 256"),
        # Reuse the compute descriptor layout, but finish partials on a
        # dedicated graph edge before any spatial or history consumer.
        ("irradiance=frame->output; m_pending.push_back(frame); error.clear(); return true;",
         """irradiance=frame->output;
        m_pending.push_back(frame);
        if (frame->bay.reductionPending)
        {
            RGTextureHandle reduced;
            if (!Composite(graph,context,lighting,lighting.diffuseResponse,reduced,error))
                return false;
            frame->bay.reductionPending=false;
            irradiance=reduced;
        }
        error.clear(); return true;"""),
        ("struct GICompositeData\n        {", """struct GICompositeData
        {
            bool reduction=false;"""),
        ("resources.frame=*pending;", """resources.frame=*pending;
        resources.reduction=resources.frame->bay.reductionPending;"""),
        ("context.litReflections?1u:0u,0,0}};", "context.litReflections?1u:0u,resources.reduction?1u:0u,0}};"),
        ("output = graph.CreateTexture(desc, RenderWorkClass::Lighting);\n        if(!output.IsValid()) {error=\"GI replacement",
         "output=resources.reduction ? resources.frame->output : graph.CreateTexture(desc, RenderWorkClass::Lighting);\n"
         "        if(!output.IsValid()) {error=\"GI replacement"),
        (" view.format=RHIFormat::RGBA16_FLOAT;\n                d.outputView=b.Write(b.CreateTextureView(output,view),MakeRGAccessDesc(RHIResourceState::UnorderedAccess,RHIShaderStage::Compute));",
         """ view.format=RHIFormat::RGBA16_FLOAT;
                const auto uav=b.CreateTextureView(output,view);
                const auto access=MakeRGAccessDesc(RHIResourceState::UnorderedAccess,RHIShaderStage::Compute);
                d.outputView=d.reduction ? b.ReadWrite(uav,access) : b.Write(uav,access);"""),
        ('const bool composed=graph.AddPass<GICompositeData>("DiffuseGIReplacement",RenderGraphPassType::Compute,',
         """const bool composed=graph.AddGraphCallback(resources.reduction ? "BayReduce" : "BayResolve", context, [&](RenderGraph& owner) {
            owner.AddPass<GICompositeData>(resources.reduction ? "BayReduceSamples" : "DiffuseGIReplacement",RenderGraphPassType::Compute,
                RenderGraphQueueAffinity::Graphics,"""),
        ("""                c.Commands().Dispatch((d.width+7)/8,(d.height+7)/8,1);
            });
        if(!composed)""",
         """                if (!d.frame->bay.Compute(c.Commands(),d.width,d.height,d.reduction))
                    c.MarkExecutionFailed("Bay compose timestamp unavailable");
            });
        });
        if(!composed)"""),
        ("        struct ReadbackData { Ref<DiffuseGIFrame> frame; };",
         """        if (resources.reduction) return true;
        struct ReadbackData { Ref<DiffuseGIFrame> frame; };"""),
        ("constants.bay=frame->bay.constants;", """constants.bay=frame->bay.constants;
        constants.extentSamplesSeed[2]=Bay::session->panel;"""),
        ("Bay::session->Prepare(frame->bay,*m_device,context,selected)",
         "Bay::session->Prepare(frame->bay,*m_device,context,selected,materials)"),
    ):
        source = replace(source, before, after)
    return "#define RVX_BAY_COVERAGE 1\n" + source


def transform(path, source, *, coverage=False, motion=False, parked=False, layers=False):
    if layers:
        if not coverage or motion or parked:
            raise ValueError("Layer qualification uses the stationary coverage host")
        if path.name == "DiffuseGI.cpp":
            source = "#define RVX_BAY_LAYERS 1\n" + source
    if parked:
        if not motion:
            raise ValueError("The parked image control requires cart motion")
        source = "#define RVX_BAY_PARKED 1\n" + source
    if motion and not coverage:
        raise ValueError("Cart instrumentation requires the coverage bindings")
    if path.name == "RoadsideStationSample.cpp":
        source = replace(lamp.scenario(source),
            "    if (!m_walkthrough)\n        return true;\n\n    m_position = ForecourtSpawn;",
            """    if (!m_walkthrough)
    {
        if (!m_placed || !m_environment.IsValid() ||
            !std::ranges::all_of(m_models, &LoadedSampleModel::IsFullyResident))
            return false;
        // Both the authored Bay camera and placed transforms enter the
        // first measured snapshot. Do not trace the loading view.
        auto& rt = context.renderSettings.rayTracing;
        rt.enabled = true;
        rt.enableDiffuseGI = true;
        rt.enableLitReflections = false;
        rt.enableShadows = false;
        rt.enableReflections = false;
        rt.maxRaysPerPixel = 1;
        rt.diffuseGIDiagnosticView = RenderDiffuseGIDiagnosticView::RawDiffuse;
        context.renderSettingsDirty = true;
        return true;
    }

    m_position = ForecourtSpawn;""")
        if motion:
            source = replace(source, "namespace RVX\n{", """#define RVX_BAY_CART_SAMPLE 1
#include "BayCart.h"
namespace RVX
{""")
            source = replace(source, "bool ApplyBayLampTick(SampleContext& context, uint64 tick)",
                """bool ApplyBayCartTick(SampleContext& context, uint64 tick)
{
    return Bay::MoveCart(context,tick);
}

bool ApplyBayLampTick(SampleContext& context, uint64 tick)""")
            source = replace(source, "        // Both the authored Bay camera",
                """        if (s_keyMode!=Bay::LampMode::Static || m_models.size()!=StationProps.size()+2 ||
            std::string_view(StationProps[0].assetId)!="workshop-tool-cart-cooked-v1" ||
            !Bay::BindCart(context,m_models[2],StationProps[0].floorCenter))
        {
            outError = "Could not bind the authored Bay cart";
            return false;
        }
        // Both the authored Bay camera""")
        return source
    if path.name == "SampleRunner.cpp":
        source = lamp.runner(source)
        if motion:
            source = replace(source,"    bool ApplyBayLampTick(SampleContext&, uint64);",
                """    bool ApplyBayLampTick(SampleContext&, uint64);
    bool ApplyBayCartTick(SampleContext&, uint64);""")
            source = replace(source, "ahead || !ApplyBayLampTick(context, deterministicTick + 1)",
                """ahead || !ApplyBayCartTick(context, deterministicTick + 1) ||
                         !ApplyBayLampTick(context, deterministicTick + 1)""")
        return source
    source = descriptors.transform(path, source)
    if path.name == "RayTracingPipelines.cpp":
        return coverage_bindings(path, source) if coverage else source
    if path.name != "DiffuseGI.cpp":
        raise ValueError(path)
    source = trace_bindings(path, source)
    source = replace(source, "namespace RVX\n{", """#include "BayCache.h"
namespace RVX
{""")
    source = replace(source, "        const auto& geometry=m_scene->GetGeometryRecords();",
        """        const auto& geometry=m_scene->GetGeometryRecords();
        LightingLightCandidate selected{};
        const auto& stats = m_scene->GetStats();
        const bool selectedOK = Bay::Select(context, selected);
        const auto rejected = std::count_if(materials.begin(), materials.end(), [](const auto& m){
            return m.sourceMaterialValid!=1 || (m.sourceTextureFlags & ~31u)!=0 ||
                   m.shadingModel==1 || m.shadingModel>3;
        });
        RVX_RENDER_INFO("G28Tables seq={} instances={} skip={} materials={} rejected={} textures={} indices={} uvs={} normals={} tangents={} lamp={} cd={} selected={}",
            frame->sequence, stats.instanceCount, stats.skippedCount, materials.size(), rejected,
            stats.materialTextureCount, stats.alphaIndexBufferCount, stats.alphaUVBufferCount,
            stats.alphaNormalBufferCount, stats.alphaTangentBufferCount,
            selected.lightId, selected.normalizedIntensity, selectedOK);
        if (!selectedOK) return fail("Missing exact Bay inspection lamp");""")
    source = replace(source, "        uint64 sequence = 0;", """        Bay::Frame bay;
        uint64 sequence = 0;""")
    source = replace(source,
        "return pointLight.lightId != 0 ? sizeof(PointBounce::Counters) : PointBounce::RVX_GI_BASE_BYTES;",
        "return bay.readbackBytes;")
    source = replace(source, "PointBounce::Constants pointBounce{};", "Bay::Constants bay{};")
    # Bay owns the mutually exclusive b6 tail, so no point-light payload
    # may overwrite it. Preserve the ordinary producer in the Render library.
    start = source.index("        if (frame->pointLights.enabled)\n        {\n            // b6")
    end = source.index("        frame->constants=Upload(", start)
    source = source[:start] + """        if (frame->pointLights.enabled || context.pointBounceProbe || split)
            return fail("Bay cannot share the point-light constant tail");
""" + source[end:]
    source = replace(source, "offsetof(GIConstants, pointBounce)", "offsetof(GIConstants, bay)")
    source = replace(source, "sizeof(GIConstants) == 224", "sizeof(GIConstants) == 208")
    start = source.index("        if (context.pointBounceProbe)\n        {\n            // For a world-space point")
    end = source.index("        frame->litReflections=", start)
    source = source[:start]+"""        if (!Bay::session)
        {
            Bay::session=std::make_unique<Bay::Session>();
            if (!Bay::session->Begin(this))
                return fail("G28 session initialization failed");
        }
        if (Bay::session->owner != this || !Bay::session->Prepare(frame->bay,*m_device,context,selected))
            return fail("G28 inputs or timestamp resources unavailable");
        constants.bay=frame->bay.constants;
""" + source[end:]
    source = replace(source, "constexpr PointBounce::Counters zero{};", "constexpr std::array<uint8,Bay::RVX_FIELD_OFFSET + Bay::RVX_FIELD_BYTES> zero{};")
    source = replace(source, "zero.data(), frame->CounterBytes()", "zero.data(), zero.size()")
    source = replace(source, "counters.size = frame->CounterBytes();", "counters.size = frame->bay.storageBytes;")
    source = replace(source, "counters.memoryType=RHIMemoryType::Readback;", "counters.size=frame->CounterBytes(); counters.memoryType=RHIMemoryType::Readback;")
    source = replace(source, 'if(!graph.AddPass<PassData>("DiffuseGICounterClear",RenderGraphPassType::Copy,',
        '''if(!graph.AddGraphCallback("BayStage", context, [&](RenderGraph& owner) {
            owner.AddPass<PassData>("DiffuseGICounterClear",RenderGraphPassType::Copy,RenderGraphQueueAffinity::Graphics,''')
    source = replace(source, "d.frame=frame; b.Read(frame->zeroHandle,", """d.frame=frame;
              if (frame->bay.Warm()) b.Read(frame->bay.resident,RHIResourceState::CopySource);
              b.Read(frame->zeroHandle,""")
    source = replace(source, "0, 0, d.frame->CounterBytes());\n            })) return fail",
        """0, 0, d.frame->bay.Warm() ? Bay::RVX_FIELD_OFFSET : Bay::RVX_FIELD_OFFSET + Bay::RVX_FIELD_BYTES);
                if (d.frame->bay.Warm())
                {
                    auto* field = c.GetBuffer(d.frame->bay.resident);
                    if (!field) { c.MarkExecutionFailed("Missing Bay field"); return; }
                    c.Commands().CopyBuffer(field,d.frame->counters.Get(),0,Bay::RVX_FIELD_OFFSET,Bay::RVX_FIELD_BYTES);
                }
            });
        })) return fail""")
    source = replace(source, 'return graph.AddPass<ReadbackData>("DiffuseGIDiagnosticReadback",RenderGraphPassType::Copy,',
        '''return graph.AddGraphCallback("BayPublish", context, [&](RenderGraph& owner) {
            owner.AddPass<ReadbackData>("DiffuseGIDiagnosticReadback",RenderGraphPassType::Copy,RenderGraphQueueAffinity::Graphics,''')
    source = replace(source, "d.frame=frame; b.Read(frame->counterHandle,", """d.frame=frame;
              if (frame->bay.Updating()) b.Write(frame->bay.resident,RHIResourceState::CopyDest);
              b.Read(frame->counterHandle,""")
    source = replace(source, """                d.frame->readbackRecorded = true;
            });""", """                if (d.frame->bay.Updating())
                {
                    auto* field=c.GetBuffer(d.frame->bay.resident);
                    if (!field) { c.MarkExecutionFailed("Missing Bay update"); return; }
                    const auto offset = d.frame->bay.constants.job[0] * 16;
                    c.Commands().CopyBuffer(d.frame->counters.Get(),field,
                        Bay::RVX_FIELD_OFFSET + offset, offset, Bay::RVX_ROW*16);
                }
                d.frame->readbackRecorded = true;
            });
        });""")
    source = replace(source, "{ frame->completion=completion; return true; }", """{
                if (!frame->bay.Submit(completion)) return false;
                frame->completion=completion;
                return true;
            }""")
    source = replace(source, "            frame->abandoned=true;", "        { frame->abandoned=true; frame->bay.Abandon(); }")
    source = replace(source, "std::memcpy(counts.data(), bytes, static_cast<size_t>(frame->CounterBytes()));",
        """std::memcpy(counts.data(),bytes,PointBounce::RVX_GI_BASE_BYTES);
                if (!Bay::session->Complete(frame->bay,bytes))
                {
                    counts[1] |= 1;
                    counts[4] |= 0x8000000;
                    frame->bay.Abandon();
                }""")
    shutdown = "    void DiffuseGI::Shutdown()\n    {"
    source = replace(source, shutdown, shutdown+
        "\n        if (Bay::session && Bay::session->owner==this) Bay::session.reset();")
    if coverage:
        source = coverage_bindings(path, source)
    if motion:
        source = "#define RVX_BAY_CART 1\n" + source
        source = replace(source, "Bay::session->Prepare(frame->bay,*m_device,context,selected,materials)",
                         "Bay::session->Prepare(frame->bay,*m_device,context,selected,materials,*m_scene)")
        source = replace(source, "        constants.bay=frame->bay.constants;",
            """        if (!Bay::RecordCart(context,Bay::session->panel,*m_scene))
            return fail("Missing or stale Northline cart transform");
        constants.bay=frame->bay.constants;""")
    return source
