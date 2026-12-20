/**
 * FluxCsvParser.h
 * Streaming parser for InfluxDB v2 query results (annotated CSV). Bytes are pushed in as they
 * arrive and a callback gets one row at a time. Handles per-block headers, '#' annotation rows,
 * quoted fields, CRLF/LF, and an `error,reference` table (query failed after the 200).
 * Platform-neutral C++, unit-testable on the host.
 **/
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifndef FLUX_CSV_LINE_MAX
#define FLUX_CSV_LINE_MAX 512 // longest CSV row; a longer one stops the parse with TooLong
#endif
#ifndef FLUX_CSV_COLS_MAX
#define FLUX_CSV_COLS_MAX 32
#endif

// RFC 3339 ("2024-05-01T12:30:00Z", with or without a fraction, Z or +hh:mm) to UTC seconds.
bool fluxParseTime(const char *s, time_t *out);

class FluxCsvParser;

// One data row, valid only during the callback.
class FluxRow
{
public:
  int columns() const { return _n; }
  const char *name(int i) const { return _names[i]; } // column name, i < columns()
  const char *at(int i) const { return _vals[i]; }    // raw value, i < columns()
  int index(const char *name) const;        // -1 when the block has no such column
  const char *get(const char *name) const;  // nullptr when absent
  // Typed reads of a column by index (fast in a loop) or name. false: absent, empty or invalid.
  bool getFloat(int i, float *out) const;
  bool getDouble(int i, double *out) const;
  bool getTime(int i, time_t *out) const;
  bool getFloat(const char *name, float *out) const { return getFloat(index(name), out); }
  bool getDouble(const char *name, double *out) const { return getDouble(index(name), out); }
  bool getTime(const char *name, time_t *out) const { return getTime(index(name), out); }
  // Changes whenever a new header starts: column indexes looked up once stay valid while it holds.
  uint32_t headerId() const { return _headerId; }

private:
  friend class FluxCsvParser;
  const char *const *_names = nullptr;
  const char *const *_vals = nullptr;
  int _n = 0;
  uint32_t _headerId = 0;
};

// Return false to stop the parse early (not an error).
using FluxRowFn = bool (*)(const FluxRow &row, void *user);

enum class FluxCsvErr : uint8_t
{
  None,
  TooLong,    // a row longer than FLUX_CSV_LINE_MAX
  TooManyCols,
  QueryError, // the server reported an error inside the result (message())
};

class FluxCsvParser
{
public:
  void begin(FluxRowFn fn, void *user); // resets all state
  // false once the parse has ended: stopped by the callback or an error (see error()).
  bool feed(const char *data, size_t n);
  // Call at the end of the response: handles a last row without a line break.
  bool finish();

  FluxCsvErr error() const { return _err; }
  const char *message() const { return _msg; } // the server's error text for QueryError
  bool stopped() const { return _stopped; }    // the callback returned false
  uint32_t rows() const { return _rows; } // data rows handed to the callback

private:
  bool line();                  // process _line[0.._len)
  int split(char *s, char **cols);

  FluxRowFn _fn = nullptr;
  void *_user = nullptr;
  char _line[FLUX_CSV_LINE_MAX];
  size_t _len = 0;
  bool _inQuote = false;
  char _hdr[FLUX_CSV_LINE_MAX];
  char *_hdrCols[FLUX_CSV_COLS_MAX];
  char *_valCols[FLUX_CSV_COLS_MAX];
  int _hdrN = 0;
  bool _needHeader = true;
  bool _errorTable = false;
  uint32_t _headerId = 0;
  uint32_t _rows = 0;
  bool _stopped = false;
  FluxCsvErr _err = FluxCsvErr::None;
  char _msg[96] = "";
};
