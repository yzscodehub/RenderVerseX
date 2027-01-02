"""Keep full and alternate-tile observation inside one program and one host."""

import argparse
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
import build_edge as edge
from build_adaptive import HOME, RENDER, ROOT, SAMPLE, SHARED, build_host, once


def transform(path,text):
    text = edge.transform(path,text)
    if path != ROOT/edge.UNIT[0]:
        return text
    text = "#include <cstdlib>\n#include <cstring>\n"+text
    text = once(text,"PointLightGI::RVX_COUNTER_BYTES + 4u * sizeof(uint32);",
                "PointLightGI::RVX_COUNTER_BYTES + 10u * sizeof(uint32);")
    text = once(text,"sizeof(PointBounce::Counters) >= 88u","sizeof(PointBounce::Counters) >= 112u")
    text = once(text,"frame->CounterBytes() != 88u","frame->CounterBytes() != 112u")
    text = once(text,"        constexpr PointBounce::Counters zero{};","""        PointBounce::Counters zero{};
        const char* tilePolicy = std::getenv("RENDERVERSE_EDGE_TILES");
        if (!tilePolicy || (std::strcmp(tilePolicy,"0") != 0 && std::strcmp(tilePolicy,"1") != 0))
            return fail("An explicit edge coverage policy is required");
        frame->alternateTiles = tilePolicy[0]=='1';
        zero[27] = frame->alternateTiles;""")
    text = once(text,"        bool litReflections = false;","""        bool litReflections = false;
        uint32 alternateTiles = 0;""")
    text = once(text,"counts[21] != 0x45444731u","""counts[21] != 0x45444732u ||
                counts[27] != frame->alternateTiles || counts[22] > receivers || edges > counts[22] ||
                (nominal == 4u && (counts[22] || counts[23] || counts[24] || counts[25] || counts[26])) ||
                (frame->alternateTiles == 0u &&
                 (edges != counts[22] || counts[23] != counts[24] || counts[25] != counts[26]))""")
    anchor = '                static std::FILE* const trace = std::fopen("edge.csv", "wx");'
    return once(text, anchor, """                static std::FILE* const masks = std::fopen("coverage.csv", "wx");
                if (!masks || std::fprintf(masks, "%llu,%u,%u,%u,%u,%u,%u,%u,%u\\n",
                        static_cast<unsigned long long>(frame->sequence), counts[27], nominal,
                        counts[22], edges, counts[23], counts[24], counts[25], counts[26]) < 0)
                {
                    counts[1]=1;
                    counts[4]|=0x100000u;
                }
""" + anchor)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    options = parser.parse_args()
    build_host(options.tag,base=HOME,image_stem="RenderVerseSamplesCooked",schema=edge.SCHEMA,unit_suffix="edge",
               replacements=edge.UNITS,source_transform=transform,include_dir=HERE,
               source_files=[Path(__file__).resolve(),Path(edge.__file__).resolve(),
                             Path(edge.base.__file__).resolve(),edge.base.BODY,SHARED/"build.py"],
               extra_includes={row[0]:[ROOT/RENDER/"Private" if row[1]==RENDER else ROOT/SAMPLE]
                               for row in edge.UNITS})
