import unittest
import gallery_host_pair as pair
from vulkan_segments import check_segments


class TestCompletions(unittest.TestCase):
    def row(self, route="single",slot=0,buffers=1):
        return f"[01:23:45] [RHI] [info] RVX_VK_SEGMENT_DONE route={route} slot={slot} buffers={buffers}\n"

    def test_both_routes_and_empty_tail(self):
        text = self.row()*8+"unrelated\n"+self.row("plan",1)*8+self.row("array",2,2)*8
        self.assertEqual(check_segments(text),dict(completed=24,groups=3,routes={"single":8,"plan":8,"array":8}))

    def test_short_repeated_or_malformed(self):
        good = self.row()
        for text in ("",good*7,good*9,good*7+self.row("plan"),good*7+self.row(slot=2),
                     self.row(buffers=0)*8,self.row(slot=2**32)*8,good*8+"RVX_VK_SEGMENT_DONE\n",
                     good.replace("RHI","CORE")*8,good.replace("[info]","[error]")*8):
            with self.assertRaises(ValueError):
                check_segments(text)

    def test_reject_reordered_bistro_incident(self):
        items = ["GI GPU transport failed: frame=1096, rays=0, invalid=1",
                 "RenderContext: failed to retire the presentation image acquired by an abandoned frame",
                 "FrameSynchronizer: Graphics completion timeline was lost",
                 "Vulkan device idle wait failed: VK_ERROR_DEVICE_LOST",
                 "Vulkan Validation: vkFreeCommandBuffers()",
                 "VUID-vkFreeCommandBuffers-pCommandBuffers-00047\n"*10,
                 "Engine shutdown watchdog expired: 1 Worlds remain"]
        self.assertTrue(pair.bistro_loss("\n".join(items))["deviceLost"])
        for bad in (items[1:],items[:-1],items[::-1],items[:5]+items[6:]):
            with self.assertRaises(ValueError):
                pair.bistro_loss("\n".join(bad))


if __name__=="__main__":
    unittest.main()
