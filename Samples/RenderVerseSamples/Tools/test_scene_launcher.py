"""The relocated launcher has independent run labels and fixed camera evidence."""
from pathlib import Path
import unittest
from copy import deepcopy

import verify_scene_launcher as launcher


class LauncherTests(unittest.TestCase):
    def test_commands_keep_the_package_path_as_one_argument(self):
        package = (Path.cwd()/"with spaces"/"bistro-showcase").absolute()
        for api in launcher.CHECKS:
            key,argv,cmd = launcher.task("launch09r1","bistro",api,package,"e"*64,"ship09-make-bistro")
            self.assertIn("'"+package.as_posix()+"'",cmd)
            self.assertEqual(argv[-1],"build/RVXBatch01/"+key+".json")
            self.assertIn(api,key)
        for label,tag,api,pin,origin in [("bad","room","dx12","e"*64,"ship09-make-room"),
                            ("launch09r1","bistro","vk","e"*64,"ship09-make-bistro"),
                            ("launch09r1","bistro","vulkan","e"*63,"ship09-make-bistro"),
                            ("launch09r1","bistro","vulkan","e"*64,"ship09-make-room")]:
            with self.assertRaises(ValueError):
                launcher.task(label,tag,api,package,pin,origin)

    def test_validate_exact_hero_and_work(self):
        package = (Path.cwd()/"portable"/"authored-living-room").absolute()
        scratch = package.parent/"scratch"
        data = dict(sampleName="authored-living-room",requestedBackend="dx12",backend="dx12",
                    submittedFrameSequence=25,presentedFrameSequence=25,assetLoaded=True,width=2560,height=1440,
                    quality="high",requestedRenderPath="direct",showcaseProfile="realtime",actualRenderPath="direct",
                    diagnostics=True,screenshotPath=str(scratch/"frame.ppm"),fallbackReasons=[],
                    readiness=dict(waitRequested=True,ready=True,maximumFrames=2400,minimumFrames=8),
                    runtimeComposition=dict(runtimeOnlyComposition=True,cookedShaderProvider=True,
                        qualifiedCookedShaderProvider=True,cookedResourcePolicy=True,sourceShaderFallbackEnabled=False,
                        cookedShaderRoot=str(package/"Shaders"/"DX12"),
                        cookedResourceRoot=str(package/"Assets"/"AuthoredLivingRoomCooked")),
                    visualContractReceipt=dict(captureTick=8,captureCarryingFrameSequence=25,satisfied=True,
                        observedPipeline="deferred",cameraBookmarkId="hero",
                        renderExecutionReceipt=dict(backend="dx12",available=True,graphComposed=True,
                                                    executionSucceeded=True,presented=True,succeeded=True)),
                    renderDiagnostics=dict(nativeValidationEnabled=False,diffuseGIRequested=True,diffuseGICompleted=True,diffuseGIInvalidSamples=0,
                        diffuseGIFailureMask=0,completedPresentedFrameSequence=25,diffuseGIFrameSequence=25,
                        sceneGIRequest="diffuse",sceneGISamples=1,materialUsedFallback=False,
                        diffuseGIRays=151,litReflectionRays=0,renderSceneFrameSequence=25,activeCameraIdentity=7,
                        sceneGI=dict(receivers=100,litReflections=False,shadowTruncated=0)))
        v = data["visualContractReceipt"]
        v.update(deterministicQualification=False,fixedTimeNumerator=1,fixedTimeDenominator=60,
                 captureSceneRevision=5,captureSurfaceGeneration=2,captureConfigurationRevision=3,
                 captureCameraEntityPacked=7,captureSceneRuntimeId=1)
        v["renderExecutionReceipt"].update(
            frameIdentity=dict(frameSequence=25,sceneRevision=5,surfaceGeneration=2,configurationRevision=3),
            viewIdentity=dict(sceneRuntimeId=1,cameraEntityPacked=7,role="main",subViewIndex=0))
        data["pass"]=True
        self.assertEqual(launcher.check_report(data,"room","dx12",package,scratch)["frame"],25)
        for change in (dict(backend="vulkan"),dict(submittedFrameSequence=26),dict(fallbackReasons=["fallback"]),
                       dict(runtimeComposition=dict(data["runtimeComposition"],sourceShaderFallbackEnabled=True)),
                       dict(renderDiagnostics=dict(data["renderDiagnostics"],diffuseGIRays=20))):
            with self.assertRaises(ValueError):
                launcher.check_report(dict(data,**change),"room","dx12",package,scratch)
        for bad in (dict(deterministicQualification=True),dict(captureSceneRevision=6),dict(captureCameraEntityPacked=9)):
            with self.assertRaises(ValueError):
                launcher.check_report(dict(data,visualContractReceipt=dict(v,**bad)),"room","dx12",package,scratch)
        cinema = deepcopy(data)
        cinema.update(backend="vulkan",requestedBackend="vulkan",width=3840,height=2160,showcaseProfile="cinematic")
        cinema["runtimeComposition"]["cookedShaderRoot"]=str(package/"Shaders"/"Vulkan")
        cinema["visualContractReceipt"]["renderExecutionReceipt"]["backend"]="vulkan"
        d = cinema["renderDiagnostics"]
        d.update(sceneGIRequest="lit",sceneGISamples=2,diffuseGIRays=300,litReflectionRays=75)
        d["sceneGI"]["litReflections"]=True
        self.assertEqual(launcher.check_report(cinema,"room","vulkan",package,scratch)["reflected"],75)
        for bad in (dict(litReflectionRays=0),dict(sceneGI=dict(d["sceneGI"],shadowTruncated=1)),
                    dict(sceneGI=dict(d["sceneGI"],litReflections=False)),dict(nativeValidationEnabled=True)):
            with self.assertRaises(ValueError):
                launcher.check_report(dict(cinema,renderDiagnostics=dict(d,**bad)),"room","vulkan",package,scratch)
        ordered = dict(qualificationPrefix=launcher.migration.QUALIFICATION_PREFIX)
        order = launcher.migration.OPAQUE_SOURCE_ORDER
        packets = launcher.migration.COOKED_ORDER_PACKETS
        with self.assertRaisesRegex(ValueError,"Missing qualified opaque source order"):
            launcher.check_report(cinema,"room","vulkan",package,scratch,product=ordered)
        d.update({order:15000000000000000001,packets:2,"gpuDrivenOpaqueDirectDrawCount":2})
        qualified = launcher.check_report(cinema,"room","vulkan",package,scratch,product=ordered)
        self.assertEqual({key:qualified[key] for key in (order,packets)},{order:d[order],packets:d[packets]})
        with self.assertRaisesRegex(ValueError,"Unexpected opaque source order"):
            launcher.check_report(cinema,"room","vulkan",package,scratch)


if __name__=="__main__":
    unittest.main()
