/* Stand-in for /usr/lib/libtzcapturec.so, which a sideloaded app may not open.
 * libvideo-capture-impl-sec.so lists this library as DT_NEEDED but calls TZCAPTURE_*
 * only from the protected-content capture path. The app loads this stub RTLD_GLOBAL
 * before impl-sec, allowing normal video-plane capture to load. All secure calls fail.
 */
int TZCAPTURE_Initialize(void) { return -1; }
int TZCAPTURE_Capture_screen(void) { return -1; }
int TZCAPTURE_Finalize(void) { return -1; }
