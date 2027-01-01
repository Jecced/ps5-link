"""可选本地图片转换依赖的像素和文件格式测试，仅生成合成测试图。"""
import io
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "skills/ps5-link/scripts"))
import ps5_link as api

try:
    from PIL import Image
    import ispc_texcomp
except ImportError:
    Image = None


@unittest.skipUnless(Image, "转换测试需要 Pillow 和 ispc_texcomp")
class Conversion(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.source = Path(tmp.name) / "合成图.jpg"
        im = Image.new("RGB", (720, 480), (33, 167, 70))
        im.paste((215, 87, 21), (400, 0, 720, 480))
        im.save(self.source, quality=95)

    def check_image(self, title, kind, size, fmt):
        data = api.prepare_art(self.source, title, kind)
        with Image.open(io.BytesIO(data)) as result:
            self.assertEqual((result.size, result.format), (size, fmt))
            self.assertLess(result.getpixel((20, 20))[0], 45)
            self.assertGreater(result.getpixel((size[0] - 20, 20))[0], 200)
        prepared = self.source.with_suffix("." + fmt.lower())
        prepared.write_bytes(data)
        self.assertEqual(api.prepare_art(prepared, title, kind), data)
        if fmt == "DDS":
            self.assertEqual(len(data), 8294548)
            self.assertEqual(data[128], 98)

    def test_icon(self):
        self.check_image("PPSA12345", "icon", (512, 512), "PNG")

    def test_ps5(self):
        for kind in ("cover", "splash"):
            self.check_image("PPSA12345", kind, (3840, 2160), "DDS")

    def test_ps4(self):
        for kind in ("cover", "splash"):
            self.check_image("CUSA12345", kind, (1920, 1080), "PNG")

    def test_bad_dds(self):
        self.source.write_bytes(b"DDS invalid")
        with self.assertRaises(api.Failure):
            api.prepare_art(self.source, "PPSA12345", "cover")


if __name__ == "__main__":
    unittest.main(verbosity=2)
