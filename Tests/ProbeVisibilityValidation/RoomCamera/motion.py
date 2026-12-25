"""Add short capture and camera motion to the isolated G2.7 host."""


def transform(source: str) -> str:
    def replace(anchor: str, replacement: str) -> None:
        nonlocal source
        if source.count(anchor) != 1:
            raise ValueError(f"SampleRunner camera trace anchor is missing or ambiguous: {anchor[:70]}")
        source = source.replace(anchor, replacement)

    replace(
        "    int SampleRunner::Run(int argc, char* argv[]) const\n    {",
        """    int SampleRunner::Run(int argc, char* argv[]) const
    {
        char seriesOption[4]{};
        size_t seriesLength = 0;
        if (getenv_s(&seriesLength, seriesOption, sizeof(seriesOption), "RVX_G271_SERIES") ||
            (seriesLength && (seriesLength != 2 || seriesOption[0] < '0' || seriesOption[0] > '2')))
            return 1;
        const uint32 roomSeriesMode = seriesLength ? seriesOption[0] - '0' : 0;
""",
    )
    replace(
        "            const auto applyContractCamera =",
        """            // Keep a cropped RGB witness of exact presented frames. The
            // capture API transfers the full image, so this is not a timing mode.
            constexpr uint32 SeriesX = 1800, SeriesY = 48;
            constexpr uint32 SeriesWidth = 140, SeriesHeight = 112;
            constexpr uint32 SeriesFirst = 16, SeriesLast = 119;
            std::ofstream roomSeries;
            uint64 roomSeriesCount = 0;
            uint64 roomSeriesPreviousFrame = 0;
            uint64 roomSeriesPreviousCut = 0;
            Vec3 roomSeriesEye(0.0f);
            const auto writeRoomSeries = [&](uint64 tick, uint64 frame, uint64 requestId,
                                             const RenderDiagnosticsSnapshot& snap)
            {
                const auto& capture = snap.lastCapture;
                const auto& receipt = snap.frameFeatures.executionReceipt;
                const auto& temporal = receipt.postProcess;
                const auto pose = engine.GetRenderRuntimeDiagnostics();
                const bool rgba = capture.format == RHIFormat::RGBA8_UNORM ||
                                  capture.format == RHIFormat::RGBA8_UNORM_SRGB;
                const bool bgra = capture.format == RHIFormat::BGRA8_UNORM ||
                                  capture.format == RHIFormat::BGRA8_UNORM_SRGB;
                if (tick != SeriesFirst + roomSeriesCount || tick > SeriesLast || !frame ||
                    (roomSeriesPreviousFrame && frame != roomSeriesPreviousFrame + 1) ||
                    snap.lastPublishedFrameSequence != frame ||
                    snap.lastSubmittedFrameSequence != frame ||
                    snap.lastPresentedFrameSequence != frame ||
                    !capture.IsComplete() || capture.kind != RenderFrameCaptureKind::Color ||
                    capture.requestId != requestId || capture.frameSequence != frame ||
                    capture.width != 2560 || capture.height != 1440 ||
                    capture.bytesPerPixel != 4 || (!rgba && !bgra) ||
                    capture.rowPitch < capture.width * 4 ||
                    capture.bytes.size() < uint64(capture.rowPitch) * capture.height ||
                    !pose.available || pose.requiredSceneFrameSequence != frame ||
                    !pose.cameraIdentity || !pose.cameraCutRevision || !pose.temporalEpoch ||
                    receipt.viewIdentity.cameraEntityPacked != pose.cameraIdentity ||
                    receipt.frameIdentity.sceneRevision != pose.requiredSceneRevision ||
                    receipt.frameIdentity.frameSequence != frame ||
                    !receipt.frameIdentity.IsValid() || !receipt.succeeded || !receipt.presented ||
                    !temporal.taaExecuted || !temporal.historyCommitted ||
                    !std::isfinite(temporal.currentJitterPixels.x) ||
                    !std::isfinite(temporal.currentJitterPixels.y))
                    return false;

                if (roomSeriesPreviousCut)
                {
                    const bool cutting = roomSeriesMode == 2 && tick == 55;
                    if (cutting ? (pose.cameraCutRevision != roomSeriesPreviousCut + 1 ||
                                   temporal.historySampled ||
                                   temporal.historyResetReasons == RenderHistoryResetReason::None)
                                : pose.cameraCutRevision != roomSeriesPreviousCut)
                        return false;
                }

                if (roomSeriesCount == 0)
                {
                    // This is the same freshly created run directory used by
                    // the final screenshot, never an arbitrary output path.
                    const std::filesystem::path dest =
                        std::filesystem::path(options.common.screenshotPath).parent_path() / "trace.bin";
                    std::error_code ec;
                    if (std::filesystem::exists(dest, ec) || ec)
                        return false;
                    roomSeries.open(dest, std::ios::binary);
                    if (!roomSeries)
                        return false;
                    constexpr char magic[8] = {'G', '2', '7', '1', 'R', 'G', 'B', 0};
                    const std::array<uint32, 8> descriptor{
                        1, roomSeriesMode, SeriesX, SeriesY, SeriesWidth, SeriesHeight,
                        SeriesFirst, SeriesLast};
                    roomSeries.write(magic, sizeof(magic));
                    roomSeries.write(reinterpret_cast<const char*>(descriptor.data()), sizeof(descriptor));
                }
                const std::array<uint64, 12> identity{
                    tick, frame, requestId, pose.cameraIdentity, pose.cameraCutRevision,
                    pose.temporalEpoch, receipt.frameIdentity.surfaceGeneration,
                    receipt.frameIdentity.configurationRevision, receipt.frameIdentity.sceneRevision,
                    uint64(temporal.historySampled), uint64(temporal.historyCommitted),
                    uint64(temporal.historyResetReasons)};
                const std::array<float32, 5> camera{
                    roomSeriesEye.x, roomSeriesEye.y, roomSeriesEye.z,
                    temporal.currentJitterPixels.x, temporal.currentJitterPixels.y};
                roomSeries.write(reinterpret_cast<const char*>(identity.data()), sizeof(identity));
                roomSeries.write(reinterpret_cast<const char*>(camera.data()), sizeof(camera));
                std::array<uint8, SeriesWidth * 3> row{};
                for (uint32 y = SeriesY; y < SeriesY + SeriesHeight; ++y)
                {
                    const uint32 sourceY = capture.originBottomLeft ? capture.height - 1 - y : y;
                    const auto* first = capture.bytes.data() +
                        uint64(sourceY) * capture.rowPitch + SeriesX * 4;
                    for (uint32 x = 0; x < SeriesWidth; ++x)
                    {
                        row[x * 3] = first[x * 4 + (bgra ? 2 : 0)];
                        row[x * 3 + 1] = first[x * 4 + 1];
                        row[x * 3 + 2] = first[x * 4 + (bgra ? 0 : 2)];
                    }
                    roomSeries.write(reinterpret_cast<const char*>(row.data()), row.size());
                }
                ++roomSeriesCount;
                roomSeriesPreviousFrame = frame;
                roomSeriesPreviousCut = pose.cameraCutRevision;
                if (tick == SeriesLast)
                    roomSeries.close();
                return bool(roomSeries);
            };

            const auto applyContractCamera =""",
    )
    replace(
        "                if (!markCut && fixedBookmark && readBookmarkStamp() == fixedBookmark)",
        """                const uint64 seriesTick = deterministicEpochActive ? deterministicTick + 1 : 0;
                const bool moving = roomSeriesMode == 2 && seriesTick >= 43 && seriesTick <= 55;
                if (moving && seriesTick == 55)
                    markCut = true;
                if (!markCut && !moving && fixedBookmark && readBookmarkStamp() == fixedBookmark)""",
    )
    replace(
        "                Vec3 target(pose.target[0], pose.target[1], pose.target[2]);",
        """                Vec3 target(pose.target[0], pose.target[1], pose.target[2]);
                if (moving)
                {
                    const Vec3 forward = glm::normalize(target - position);
                    const Vec3 right = glm::normalize(glm::cross(forward, Vec3(0.0f, 1.0f, 0.0f)));
                    const uint64 step = seriesTick <= 48 ? seriesTick - 42 : 55 - seriesTick;
                    const Vec3 offset = right * (0.02f * static_cast<float32>(step) / 6.0f);
                    position += offset;
                    target += offset;
                }""",
    )
    replace(
        "                fixedBookmark = readBookmarkStamp();",
        """                if (roomSeriesMode)
                    roomSeriesEye = position;
                fixedBookmark = readBookmarkStamp();""",
    )
    replace(
        "                    const bool captureFrame = windowFrame ||",
        """                    const bool traceFrame = roomSeriesMode && deterministicEpochActive &&
                        nextLogicalTick >= SeriesFirst && nextLogicalTick <= SeriesLast;
                    const bool captureFrame = traceFrame || windowFrame ||""",
    )
    replace(
        "                    const uint64 captureRequestId = temporalCapture.RequestId(nextLogicalTick);",
        """                    const uint64 captureRequestId = roomSeriesMode
                        ? nextLogicalTick
                        : temporalCapture.RequestId(nextLogicalTick);""",
    )
    replace(
        """                        if (captureFrame && captureQueued && waitResult.Reached() &&
                            (!windowFrame || explicitCaptureTick))""",
        """                        if (traceFrame && (!captureQueued || !waitResult.Reached() ||
                            !writeRoomSeries(deterministicTick, targetSequence, captureRequestId, diagnostics)))
                        {
                            error = "Failed qualified room trace at tick " + std::to_string(deterministicTick);
                            engine.RequestShutdown();
                            break;
                        }
                        if (roomSeriesMode && explicitCaptureTick &&
                            roomSeriesCount != SeriesLast - SeriesFirst + 1u)
                        {
                            error = "Room trace ended without its required presented frames";
                            engine.RequestShutdown();
                            break;
                        }
                        if (!traceFrame && captureFrame && captureQueued && waitResult.Reached() &&
                            (!windowFrame || explicitCaptureTick))""",
    )
    replace(
        "!(windowFrame ? windowFrameWritten : screenshotWritten)",
        "!(traceFrame ? roomSeriesCount == deterministicTick - SeriesFirst + 1 : "
        "(windowFrame ? windowFrameWritten : screenshotWritten))",
    )
    replace("constexpr uint64 FinalDrainCaptureRequestId = 2;",
            "const uint64 FinalDrainCaptureRequestId = roomSeriesMode ? 121 : 2;")
    return "#include <cstdlib>\n" + source
