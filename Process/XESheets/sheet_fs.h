/**
 * @file sheet_fs.h
 * @brief RFC 4180 CSV file persistence for XESheets
 */

#ifndef __SHEET_FS_H__
#define __SHEET_FS_H__

#include "sheet_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Export active tab to CSV file following RFC 4180 */
bool SheetFSExportCSV(SheetWorkbook* wb, const char* filepath);

/* Import CSV file into active tab following RFC 4180 */
bool SheetFSImportCSV(SheetWorkbook* wb, const char* filepath);

/* Native multi-tab .xes workbook persistence */
bool SheetFSExportXES(SheetWorkbook* wb, const char* filepath);
bool SheetFSImportXES(SheetWorkbook* wb, const char* filepath);

/* Format-auto-dispatching Save / Load (.xes or .csv) */
bool SheetFSSaveWorkbook(SheetWorkbook* wb, const char* filepath);
bool SheetFSLoadWorkbook(SheetWorkbook* wb, const char* filepath);

/* Phase D: Export active tab to formatted HTML, Markdown, or PDF 1.4 */
bool SheetFSExportHTML(SheetWorkbook* wb, const char* filepath);
bool SheetFSExportMarkdown(SheetWorkbook* wb, const char* filepath);
bool SheetFSExportPDF(SheetWorkbook* wb, const char* filepath);

#ifdef __cplusplus
}
#endif

#endif /* __SHEET_FS_H__ */
