COFF fixtures for the symbol reader of Windows component builds (exec/component), built with Clang:

    F="--target=x86_64-pc-windows-msvc -fms-extensions -O1 -c"
    clang++ $F symbols.cpp -o symbols.obj
    python3 to_bigobj.py symbols.obj symbols-bigobj.obj
    clang++ $F empty.cpp -o empty.obj
