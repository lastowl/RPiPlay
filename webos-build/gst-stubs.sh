# Shared by the receiver and silent hardware probes. Run inside the builder.
# Create stub ARM shared libraries that export GStreamer/glib symbols.
# These provide link-time resolution so the linker creates proper PLT entries.
# At runtime on the TV, the real libraries provide the actual implementations.
echo "=== Creating stub libraries ==="
mkdir -p /deps/stub-libs

# Collect all undefined GStreamer/glib symbols from our object files
arm-webos-linux-gnueabi-nm -u $WORKDIR/obj/*.o 2>/dev/null \
    | grep "U " | sed "s/.*U //" | sort -u \
    | grep -E "^(gst_|g_type_|g_object_|g_error_|_gst_|GST_)" > /tmp/gst_syms.txt

echo "  Found $(wc -l < /tmp/gst_syms.txt) GStreamer/glib symbols to stub"

# Generate C source with stub implementations for all symbols
# _gst_buffer_type is a variable (GType), not a function — handle separately
{
    while IFS= read -r sym; do
        if [ "$sym" = "_gst_buffer_type" ]; then
            echo "unsigned long _gst_buffer_type = 0;"
        else
            echo "void ${sym}(void) {}"
        fi
    done < /tmp/gst_syms.txt
} > /tmp/gst_stubs.c

for lib in gstreamer-1.0 gstapp-1.0 gstvideo-1.0 gobject-2.0 glib-2.0; do
    $CC $CFLAGS -shared /tmp/gst_stubs.c -o /deps/stub-libs/lib${lib}.so \
        -Wl,-soname,lib${lib}.so.0 -nostdlib
    echo "  created stub lib${lib}.so (with real symbol exports)"
done
