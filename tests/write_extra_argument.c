#include "mapped_file_io.h"

void write_with_extra_argument(const char *path, const char *backup)
{
    mapped_file_status status;
    MAPPED_FILE_WRITE(path, status, backup, backup) {} END_WRITE;
}
