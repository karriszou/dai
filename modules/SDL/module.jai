#assert OS == .WINDOWS || OS == .LINUX || OS == .MACOS, "SDL requires its documented native platform";

#load "declarations.jai";
#load "wrappers.jai";

#if OS == .WINDOWS {
    // SDL2-static carries no default-library records of its own.
    #load "link-windows.jai";
}
