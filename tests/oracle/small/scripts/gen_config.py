import sys
value = open(sys.argv[1]).read().strip()
with open(sys.argv[2], "w") as f:
    f.write("#pragma once\n#define CORE_CONFIG " + value + "\n")
