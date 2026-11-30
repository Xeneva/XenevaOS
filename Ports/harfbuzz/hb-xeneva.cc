/* HarfBuzz on XenevaOS: fonts come in as memory blobs (hb_blob_create);
 * the build has no file access (HB_NO_OPEN), so the file loader that
 * hb_blob_create_from_file still references always fails */
#include "harfbuzz-10.1.0/src/hb.h"

extern "C" hb_blob_t* hb_blob_create_from_file_or_fail(const char* file_name) {
	(void)file_name;
	return nullptr;
}
