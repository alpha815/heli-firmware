/**
 * FluxCsvParser.cpp
 * RFC 3339 time parsing, typed row access and the streaming CSV state machine.
 **/
#include "FluxCsvParser.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------- time

// Days since 1970-01-01 of a proleptic Gregorian date (H. Hinnant's days_from_civil): no timegm().
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int64_t)doe - 719468;
}

static bool digits(const char *s, int n, int *out)
{
  int v = 0;
  for (int i = 0; i < n; i++)
  {
    if (s[i] < '0' || s[i] > '9')
    {
      return false;
    }
    v = v * 10 + (s[i] - '0');
  }
  *out = v;
  return true;
}

bool fluxParseTime(const char *s, time_t *out)
{
  int y, mo, d, h, mi, se;
  if (!s || !digits(s, 4, &y) || s[4] != '-' || !digits(s + 5, 2, &mo) || s[7] != '-' || !digits(s + 8, 2, &d) ||
      (s[10] != 'T' && s[10] != 't' && s[10] != ' ') || !digits(s + 11, 2, &h) || s[13] != ':' ||
      !digits(s + 14, 2, &mi) || s[16] != ':' || !digits(s + 17, 2, &se))
  {
    return false;
  }
  if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 60)
  {
    return false;
  }
  const char *p = s + 19;
  if (*p == '.')
  {
    p++;
    while (*p >= '0' && *p <= '9')
    {
      p++;
    }
  }
  int64_t offset = 0;
  if (*p == 'Z' || *p == 'z')
  {
    p++;
  }
  else if (*p == '+' || *p == '-')
  {
    int oh, om;
    if (!digits(p + 1, 2, &oh) || p[3] != ':' || !digits(p + 4, 2, &om))
    {
      return false;
    }
    offset = (oh * 3600 + om * 60) * (*p == '-' ? -1 : 1);
    p += 6;
  }
  else
  {
    return false;
  }
  if (*p)
  {
    return false;
  }
  const int64_t t = days_from_civil(y, (unsigned)mo, (unsigned)d) * 86400 + h * 3600 + mi * 60 + se - offset;
  *out = (time_t)t;
  return true;
}

// ---------------------------------------------------------------- row

int FluxRow::index(const char *name) const
{
  for (int i = 0; i < _n; i++)
  {
    if (!strcmp(_names[i], name))
    {
      return i;
    }
  }
  return -1;
}

const char *FluxRow::get(const char *name) const
{
  const int i = index(name);
  return i >= 0 ? _vals[i] : nullptr;
}

bool FluxRow::getDouble(int i, double *out) const
{
  if (i < 0 || i >= _n || !_vals[i][0])
  {
    return false;
  }
  char *end;
  const double v = strtod(_vals[i], &end);
  if (*end)
  {
    return false;
  }
  *out = v;
  return true;
}

bool FluxRow::getFloat(int i, float *out) const
{
  double v;
  if (!getDouble(i, &v))
  {
    return false;
  }
  *out = (float)v;
  return true;
}

bool FluxRow::getTime(int i, time_t *out) const
{
  return i >= 0 && i < _n && fluxParseTime(_vals[i], out);
}

// ---------------------------------------------------------------- parser

void FluxCsvParser::begin(FluxRowFn fn, void *user)
{
  _fn = fn;
  _user = user;
  _len = 0;
  _inQuote = false;
  _hdrN = 0;
  _needHeader = true;
  _errorTable = false;
  _headerId = 0;
  _rows = 0;
  _stopped = false;
  _err = FluxCsvErr::None;
  _msg[0] = '\0';
}

// Splits one CSV row in place (quotes removed, "" unescaped). -1: too many columns.
int FluxCsvParser::split(char *s, char **cols)
{
  int n = 0;
  char *r = s, *w = s;
  for (;;)
  {
    if (n == FLUX_CSV_COLS_MAX)
    {
      return -1;
    }
    cols[n++] = w;
    if (*r == '"')
    {
      r++;
      while (*r)
      {
        if (*r == '"')
        {
          if (r[1] == '"')
          {
            *w++ = '"';
            r += 2;
            continue;
          }
          r++;
          break;
        }
        *w++ = *r++;
      }
      while (*r && *r != ',') // nothing should follow a closing quote
      {
        r++;
      }
    }
    else
    {
      while (*r && *r != ',')
      {
        *w++ = *r++;
      }
    }
    if (*r == ',')
    {
      *w++ = '\0';
      r++;
      continue;
    }
    *w = '\0';
    return n;
  }
}

bool FluxCsvParser::line()
{
  if (_len && _line[_len - 1] == '\r')
  {
    _len--;
  }
  _line[_len] = '\0';
  const size_t len = _len;
  _len = 0;

  if (len == 0)
  {
    _needHeader = true; // a blank line ends the block
    return true;
  }
  if (_line[0] == '#')
  {
    return true; // annotation row
  }
  if (_needHeader)
  {
    memcpy(_hdr, _line, len + 1);
    _hdrN = split(_hdr, _hdrCols);
    if (_hdrN < 0)
    {
      _err = FluxCsvErr::TooManyCols;
      return false;
    }
    _needHeader = false;
    _headerId++;
    bool hasError = false, hasRef = false;
    for (int i = 0; i < _hdrN; i++)
    {
      hasError |= !strcmp(_hdrCols[i], "error");
      hasRef |= !strcmp(_hdrCols[i], "reference");
    }
    _errorTable = hasError && hasRef;
    return true;
  }

  const int n = split(_line, _valCols);
  if (n < 0)
  {
    _err = FluxCsvErr::TooManyCols;
    return false;
  }
  FluxRow row;
  row._names = _hdrCols;
  row._vals = _valCols;
  row._n = n < _hdrN ? n : _hdrN;
  row._headerId = _headerId;

  if (_errorTable)
  {
    const char *m = row.get("error");
    snprintf(_msg, sizeof(_msg), "%s", m && *m ? m : "query failed");
    _err = FluxCsvErr::QueryError;
    return false;
  }
  _rows++;
  if (_fn && !_fn(row, _user))
  {
    _stopped = true;
    return false;
  }
  return true;
}

bool FluxCsvParser::feed(const char *data, size_t n)
{
  if (_stopped || _err != FluxCsvErr::None)
  {
    return false;
  }
  for (size_t i = 0; i < n; i++)
  {
    const char c = data[i];
    if (c == '"')
    {
      _inQuote = !_inQuote; // "" toggles twice: still right
    }
    if (c == '\n' && !_inQuote)
    {
      if (!line())
      {
        return false;
      }
      continue;
    }
    if (_len + 1 >= sizeof(_line))
    {
      _err = FluxCsvErr::TooLong;
      return false;
    }
    _line[_len++] = c;
  }
  return true;
}

bool FluxCsvParser::finish()
{
  if (_stopped || _err != FluxCsvErr::None)
  {
    return false;
  }
  if (_len && !line())
  {
    return false;
  }
  return true;
}
