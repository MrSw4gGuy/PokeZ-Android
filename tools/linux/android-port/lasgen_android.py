# The generator's start on the phone (tools/linux/android-port/lasgen_android.c runs this, then gen.py): what the
# desktop's frozen lasgen sets up (tools/lasgen.spec, lasgen_utf8.py), done here, not in gen.py - gen.py is part of the
# game code's id (Makefile GAMELIB_ID), so the phone runs it unchanged and generates the same C as the PC.
import os
import sys
import types

sys.stdout.reconfigure(encoding='utf-8')
sys.stderr.reconfigure(encoding='utf-8')

# a native crash writes where it was: otherwise the log the start screen shows is empty
import faulthandler
faulthandler.enable()

TOOLS = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, TOOLS)

# jump tables worked out by plain Python (tools/lasgen_uc.py), as in lasgen: no unicorn for Android
import lasgen_uc
lasgen_uc.install()

# capstone: tools/analyze.py imports it at the top for census(), which the generator never calls - a module with
# nothing in it is enough (a native capstone build for nothing)
sys.modules['capstone'] = types.ModuleType('capstone')

# lz4: tools/nso.py's lz4.block.decompress, from lasgen_android.c's built-in module (the runtime's LZ4 decoder)
import _lasgen_lz4
lz4 = types.ModuleType('lz4')
lz4.block = types.ModuleType('lz4.block')
lz4.block.decompress = _lasgen_lz4.decompress
sys.modules['lz4'] = lz4
sys.modules['lz4.block'] = lz4.block

# gen.py as if run directly, its arguments as given to the executable (all absolute paths from runtime/gamebuild.c;
# it finds rando/ and ../runtime/game_addresses through its own __file__)
gen = os.path.join(TOOLS, 'gen.py')
sys.argv[0] = gen
import runpy
runpy.run_path(gen, run_name='__main__')
