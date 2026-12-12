Tiny PE fixtures for the import scanner (exec/pe), built with MinGW-w64:

    F="-Os -s -nostdlib -fno-asynchronous-unwind-tables -Wl,--file-alignment=512"
    x86_64-w64-mingw32-gcc $F -shared -o Bar.dll bar.c -Wl,-e,DllMainCRTStartup
    x86_64-w64-mingw32-gcc $F -shared -o foo.dll foo.c Bar.dll -Wl,-e,DllMainCRTStartup
    x86_64-w64-mingw32-gcc $F -o app.exe app.c foo.dll -lkernel32 -Wl,-e,mainCRTStartup

app.exe imports foo.dll and KERNEL32.dll; foo.dll imports Bar.dll, which is
stored here as bar.dll to check that DLL names match case-insensitively.
