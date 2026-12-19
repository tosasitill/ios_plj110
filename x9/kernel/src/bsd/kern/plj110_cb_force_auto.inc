/* Update only the root dictionary's automatic brightness preference.
 * Binary plist booleans can be shared by several keys. Append a true
 * object and change the target reference, leaving the old object intact. */
static uint64_t
plj110_cb_read_be(const uint8_t *bytes, size_t width)
{
 uint64_t value = 0;
 for (size_t i = 0; i < width; i++) value = (value << 8) | bytes[i];
 return value;
}

static void
plj110_cb_write_be(uint8_t *bytes, size_t width, uint64_t value)
{
 while (width > 0) {
  bytes[--width] = (uint8_t)value;
  value >>= 8;
 }
}

static bool
plj110_cb_fits(uint64_t value, size_t width)
{
 return width == 8 || value < (1ULL << (width * 8));
}

/* Decode the inline or integer-extended length after a plist marker. */
static bool
plj110_cb_object_length(const uint8_t **object, const uint8_t *end, uint8_t kind,
    uint64_t *length)
{
 const uint8_t *ptr = *object;
 if (ptr >= end || (*ptr & 0xf0) != kind) return false;
 *length = *ptr++ & 0xf;
 if (*length == 15) {
  if (ptr >= end || *ptr < 0x10 || *ptr > 0x13) return false;
  size_t width = 1U << (*ptr++ & 0xf);
  if ((size_t)(end - ptr) < width) return false;
  *length = plj110_cb_read_be(ptr, width);
  ptr += width;
 }
 *object = ptr;
 return true;
}

static int
plj110_cb_force_binary(uint8_t *bytes, size_t *length, size_t capacity,
    const char *key, size_t key_length, bool *added)
{
 if (*length < 40) return EINVAL;
 uint8_t *trailer = bytes + *length - 32;
 size_t offset_width = trailer[6], ref_width = trailer[7];
 if (!offset_width || offset_width > 8 || (offset_width & (offset_width - 1)) ||
     !ref_width || ref_width > 8 || (ref_width & (ref_width - 1))) return EINVAL;
 uint64_t count = plj110_cb_read_be(trailer + 8, 8);
 uint64_t root = plj110_cb_read_be(trailer + 16, 8);
 uint64_t table = plj110_cb_read_be(trailer + 24, 8);
 if (table < 8 || table > *length - 32 || root >= count ||
     count != (*length - 32 - table) / offset_width ||
     count * offset_width != *length - 32 - table ||
     !plj110_cb_fits(count - 1, ref_width)) return EINVAL;

 for (size_t i = 0; i < count; i++) {
  uint64_t offset = plj110_cb_read_be(bytes + table + i * offset_width, offset_width);
  if (offset < 8 || offset >= table) return EINVAL;
 }
 uint64_t root_offset = plj110_cb_read_be(bytes + table + root * offset_width, offset_width);
 const uint8_t *keys = bytes + root_offset, *end = bytes + table;
 uint64_t items;
 if (!plj110_cb_object_length(&keys, end, 0xd0, &items) ||
     items > (size_t)(end - keys) / (2 * ref_width)) return EINVAL;
 const uint8_t *values = keys + items * ref_width;
 uint8_t *target = NULL;
 for (size_t i = 0; i < items; i++) {
  uint64_t ref = plj110_cb_read_be(keys + i * ref_width, ref_width);
  uint64_t value_ref = plj110_cb_read_be(values + i * ref_width, ref_width);
  if (ref >= count || value_ref >= count) return EINVAL;
  const uint8_t *str = bytes + plj110_cb_read_be(bytes + table + ref * offset_width, offset_width);
  uint64_t len;
  if (!plj110_cb_object_length(&str, end, 0x50, &len) || len != key_length ||
      len > (size_t)(end - str) || memcmp(str, key, key_length)) continue;
  if (target) return EINVAL;
  target = bytes + (values - bytes) + i * ref_width;
 }
 if (target) {
  uint64_t ref = plj110_cb_read_be(target, ref_width);
  uint8_t value = bytes[plj110_cb_read_be(bytes + table + ref * offset_width, offset_width)];
  if (value == 0x09) return EALREADY;
  if (value != 0x08) return EINVAL;
 }

 const size_t extra = target ? 1 : 2;
 if (!plj110_cb_fits(count + extra - 1, ref_width)) return ENOTSUP;
 /* A missing key needs an enlarged root dictionary at a new offset.
  * Existing references keep their object indices and widths. */
 size_t new_root = table + 1 + 3 + key_length;
 size_t new_table = target ? table + 1 : new_root + 4 + 2 * (items + 1) * ref_width;
 size_t new_width = offset_width;
 while (!plj110_cb_fits(new_table - 1, new_width)) new_width *= 2;
 size_t new_length = new_table + (count + extra) * new_width + 32;
 if (new_length > capacity) return E2BIG;

 for (size_t i = count; i > 0; i--) {
  size_t index = i - 1;
  uint64_t offset = plj110_cb_read_be(bytes + table + index * offset_width, offset_width);
  if (!target && index == root) offset = new_root;
  plj110_cb_write_be(bytes + new_table + index * new_width, new_width, offset);
 }
 plj110_cb_write_be(bytes + new_table + count * new_width, new_width, table);
 bytes[table] = 0x09;
 if (target) {
  plj110_cb_write_be(target, ref_width, count);
 } else {
  plj110_cb_write_be(bytes + new_table + (count + 1) * new_width, new_width, table + 1);
  bytes[table + 1] = 0x5f;
  bytes[table + 2] = 0x10;
  bytes[table + 3] = (uint8_t)key_length;
  memcpy(bytes + table + 4, key, key_length);
  /* The seed read is bounded, so this dictionary length fits two bytes. */
  bytes[new_root] = 0xdf;
  bytes[new_root + 1] = 0x11;
  bytes[new_root + 2] = (uint8_t)((items + 1) >> 8);
  /* The integer marker plus its two bytes occupy three bytes after 0xdf. */
  bytes[new_root + 3] = (uint8_t)(items + 1);
  uint8_t *new_keys = bytes + new_root + 4;
  memcpy(new_keys, keys, items * ref_width);
  plj110_cb_write_be(new_keys + items * ref_width, ref_width, count + 1);
  uint8_t *new_values = new_keys + (items + 1) * ref_width;
  memcpy(new_values, values, items * ref_width);
  plj110_cb_write_be(new_values + items * ref_width, ref_width, count);
 }
 trailer = bytes + new_length - 32;
 memset(trailer, 0, 32);
 trailer[6] = (uint8_t)new_width;
 trailer[7] = (uint8_t)ref_width;
 plj110_cb_write_be(trailer + 8, 8, count + extra);
 plj110_cb_write_be(trailer + 16, 8, root);
 plj110_cb_write_be(trailer + 24, 8, new_table);
 *length = new_length;
 *added = target == NULL;
 return 0;
}

/* CFPreferences XML uses ordinary plist tags. Require the boolean directly
 * after the key in the root dictionary, leaving nested names untouched. */
static int
plj110_cb_force_xml(char *bytes, size_t length)
{
 static const char key[] = "<key>DisplayBrightnessAuto</key>";
 char *value = NULL;
 unsigned depth = 0;
 bool root_dict = false;
 const char *end = bytes + length;
 for (char *p = bytes; p < end; p++) {
  if (*p != '<') continue;
  size_t remaining = (size_t)(end - p);
  if ((remaining >= 4 && !memcmp(p, "<!--", 4)) ||
      (remaining >= 9 && !memcmp(p, "<![CDATA[", 9))) return ENOTSUP;
  if (remaining >= 6 && !memcmp(p, "<dict>", 6)) {
   if (!depth) root_dict = true;
   depth++;
  } else if (remaining >= 7 && !memcmp(p, "<array>", 7)) {
   depth++;
  } else if ((remaining >= 7 && !memcmp(p, "</dict>", 7)) ||
      (remaining >= 8 && !memcmp(p, "</array>", 8))) {
   if (!depth) return EINVAL;
   depth--;
  } else if (root_dict && depth == 1 && remaining >= sizeof(key) - 1 &&
      !memcmp(p, key, sizeof(key) - 1)) {
   if (value) return EINVAL;
   value = p + sizeof(key) - 1;
   while (value < end && (*value == ' ' || *value == '\t' ||
       *value == '\r' || *value == '\n')) value++;
  }
 }
 if (!root_dict || depth) return EINVAL;
 if (!value) return ENOENT;
 if ((size_t)(end - value) >= 7 && !memcmp(value, "<true/>", 7)) return EALREADY;
 if ((size_t)(end - value) >= 8 && !memcmp(value, "<true />", 8)) return EALREADY;
 if ((size_t)(end - value) >= 9 && !memcmp(value, "<false />", 9)) {
  memcpy(value, "<true /> ", 9);
  return 0;
 }
 if ((size_t)(end - value) < 8 || memcmp(value, "<false/>", 8)) return EINVAL;
 memcpy(value, "<true />", 8);
 return 0;
}
