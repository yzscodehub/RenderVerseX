import copy
import unittest

import signal_check as signal


class RebuildChecks(unittest.TestCase):
    def setUp(self):
        self.first = dict(executable="a"*64,assets={"Shaders/frame":"a","Assets/model":"b","runtime.dll":"c"},
                          controls=dict(adapter="same",jitter=[.25,-.25]),revision=(3,1,3))
        self.second = copy.deepcopy(self.first)
        self.second["executable"] = "b"*64

    def test_new_executable(self):
        signal.verify_rebuild(self.first,self.second)
        with self.assertRaises(ValueError):
            signal.verify_rebuild(self.first,self.first)

    def test_changed_attachments(self):
        for key in self.second["assets"]:
            bad = copy.deepcopy(self.second)
            bad["assets"][key] += "x"
            with self.assertRaises(ValueError):
                signal.verify_rebuild(self.first,bad)

    def test_changed_measurement(self):
        for key,value in (("controls",dict(adapter="wrong")),("revision",(4,1,3))):
            with self.assertRaises(ValueError):
                signal.verify_rebuild(self.first,dict(self.second,**{key:value}))


if __name__=="__main__":
    unittest.main()
