/*
 * BRLTTY - A background process providing access to the console screen (when in
 *          text mode) for a blind person using a refreshable braille display.
 *
 * Copyright (C) 1995-2026 by The BRLTTY Developers.
 *
 * BRLTTY comes with ABSOLUTELY NO WARRANTY.
 *
 * This is free software, placed under the terms of the
 * GNU Lesser General Public License, as published by the Free Software
 * Foundation; either version 2.1 of the License, or (at your option) any
 * later version. Please see the file LICENSE-LGPL for details.
 *
 * Web Page: http://brltty.app/
 *
 * This software is maintained by Dave Mielke <dave@mielke.cc>.
 */

#include "prologue.h"

#include <string.h>
#include <ctype.h>

#include "log.h"
#include "strfmt.h"
#include "hid_items.h"
#include "hid_tables.h"
#include "hid_braille.h"

const char *
hidBrailleGetUsageName (HidUnsignedValue usage) {
  const HidBrailleUsageEntry *entry = hidBrailleUsageEntry(usage);
  return entry? entry->header.name: NULL;
}

const char *
hidBrailleGetKeySetName (HidBrailleKeySet set) {
  static const char *const names[] = {
    [HID_BRL_KEYS_Buttons] = "Button",
    [HID_BRL_KEYS_ScreenReaderControls] = "ScreenReaderControl",
    [HID_BRL_KEYS_FrontControls] = "FrontControl",
    [HID_BRL_KEYS_LeftControls] = "LeftControl",
    [HID_BRL_KEYS_RightControls] = "RightControl",
    [HID_BRL_KEYS_TopControls] = "TopControl",
  };

  if (set >= ARRAY_COUNT(names)) return "?";
  return names[set];
}

int
hidBrailleTestItems (const HidItemsDescriptor *items) {
  const unsigned char *nextByte = items->bytes;
  size_t bytesLeft = items->count;

  HidUnsignedValue usagePage = 0;
  int isBrailleDisplay = 0;

  while (bytesLeft) {
    HidItem item;
    if (!hidNextItem(&item, &nextByte, &bytesLeft)) break;

    switch (item.tag) {
      case HID_ITM_UsagePage:
        usagePage = item.value.u;
        continue;

      case HID_ITM_Usage: {
        HidUnsignedValue page = (item.valueSize == 4)? (item.value.u >> 0X10): usagePage;
        HidUnsignedValue usage = item.value.u & UINT16_MAX;

        isBrailleDisplay = (page == HID_UPG_Braille)
                        && (usage == HID_USG_BRL_BrailleDisplay);

        continue;
      }

      case HID_ITM_Collection:
        if (isBrailleDisplay && (item.value.u == HID_COL_Application)) return 1;
        break;

      case HID_ITM_EndCollection:
      case HID_ITM_Input:
      case HID_ITM_Output:
      case HID_ITM_Feature:
        break;

      default:
        continue;
    }

    // Forget the usage. A main item discards the local items.
    isBrailleDisplay = 0;
  }

  return 0;
}

typedef struct {
  HidBrailleDescription *description;
  unsigned int buttonLimit;
  uint32_t inputBits[UINT8_MAX + 1];
  uint32_t outputBits[UINT8_MAX + 1];
  uint32_t featureBits[UINT8_MAX + 1];

  unsigned int ignoredCells;
  unsigned int ignoredRouterKeys;
} HidBrailleCollector;

static int
hidBrailleGetControlSet (const HidReportElement *element, unsigned char *set) {
  for (unsigned int depth=element->collectionDepth; depth>0; depth-=1) {
    const HidCollection *collection = &element->collections[depth - 1];
    if (collection->usagePage != HID_UPG_Braille) continue;

    switch (collection->usage) {
      case HID_USG_BRL_ScreenReaderControl:
        *set = HID_BRL_KEYS_ScreenReaderControls;
        return 1;

      case HID_USG_BRL_FrontControls:
        *set = HID_BRL_KEYS_FrontControls;
        return 1;

      case HID_USG_BRL_LeftControls:
        *set = HID_BRL_KEYS_LeftControls;
        return 1;

      case HID_USG_BRL_RightControls:
        *set = HID_BRL_KEYS_RightControls;
        return 1;

      case HID_USG_BRL_TopControls:
        *set = HID_BRL_KEYS_TopControls;
        return 1;

      default:
        break;
    }
  }

  return 0;
}

/* Classify an input element as a key. A braille page button counts wherever
 * it is declared. A Button page usage counts only within a control collection.
 */
static int
hidBrailleGetKey (
  const HidReportElement *element,
  unsigned char *set, unsigned char *number
) {
  if (element->reportType != HID_ITM_Input) return 0;
  if (element->bitSize > HID_VALUE_BITS_LIMIT) return 0;

  switch (element->usagePage) {
    case HID_UPG_Braille:
      if (element->usage < HID_BRL_BUTTON_FIRST) return 0;
      if (element->usage > HID_BRL_BUTTON_LAST) return 0;

      *set = HID_BRL_KEYS_Buttons;
      *number = hidBrailleButtonNumber(element->usage);
      return 1;

    case HID_UPG_Button:
      // An array field holds a button index rather than a button state.
      if (!(element->flags & HID_USG_FLG_VARIABLE)) return 0;

      // Usage 0 marks padding.
      if (element->usage < 1) return 0;
      if (element->usage > HID_BRL_CONTROL_LIMIT) return 0;

      if (!hidBrailleGetControlSet(element, set)) return 0;
      *number = element->usage - 1;
      return 1;

    default:
      return 0;
  }
}

static int
hidBrailleCountButtons (const HidReportElement *element, void *data) {
  unsigned int *count = data;
  unsigned char set;
  unsigned char number;

  if (hidBrailleGetKey(element, &set, &number)) *count += 1;
  return 1;
}

/* Add one cell per element, whether the report descriptor declares the whole
 * row as one main item or as one main item per cell.
 */
static void
hidBrailleAddCell (
  HidBrailleCollector *collector,
  const HidReportElement *element,
  unsigned char dots
) {
  HidBrailleCells *cells = &collector->description->cells;

  if (cells->cellCount) {
    if ((dots == cells->dots)
     && (element->reportIdentifier == cells->identifier)
     && (element->bitSize == cells->bitSize)
     && (element->bitOffset == (cells->bitOffset + (cells->cellCount * cells->bitSize)))) {
      cells->cellCount += 1;
      return;
    }

    /* Ignore another row. It isn't rendered. Prefer eight dots when the same
     * row is declared in another dot format.
     */
    if (dots <= cells->dots) {
      collector->ignoredCells += 1;
      return;
    }
  }

  cells->identifier = element->reportIdentifier;
  cells->bitOffset = element->bitOffset;
  cells->bitSize = element->bitSize;
  cells->cellCount = 1;
  cells->dots = dots;
}

static void
hidBrailleAddRouterKey (
  HidBrailleCollector *collector,
  const HidReportElement *element
) {
  HidBrailleDescription *description = collector->description;
  HidUnsignedValue setUsage = HID_USG_BRL_RouterSet1;

  for (unsigned int depth=element->collectionDepth; depth>0; depth-=1) {
    const HidCollection *collection = &element->collections[depth - 1];
    if (collection->usagePage != HID_UPG_Braille) continue;
    if (collection->usage < HID_USG_BRL_RouterSet1) continue;
    if (collection->usage > HID_USG_BRL_RouterSet3) continue;

    setUsage = collection->usage;
    break;
  }

  HidBrailleRouterSet *set = NULL;

  for (unsigned int index=0; index<description->routerSetCount; index+=1) {
    HidBrailleRouterSet *candidate = &description->routerSets[index];

    if (candidate->usage == setUsage) {
      set = candidate;
      break;
    }
  }

  if (!set) {
    if (description->routerSetCount == HID_BRL_ROUTER_SET_COUNT) {
      collector->ignoredRouterKeys += 1;
      return;
    }

    set = &description->routerSets[description->routerSetCount++];
    set->usage = setUsage;
    set->identifier = element->reportIdentifier;
    set->bitOffset = element->bitOffset;
    set->bitSize = element->bitSize;
    set->keyCount = 1;
    return;
  }

  // Require the keys of a set to be consecutive - see hid_braille.h.
  if ((element->reportIdentifier != set->identifier)
   || (element->bitSize != set->bitSize)
   || (element->bitOffset != (set->bitOffset + (set->keyCount * set->bitSize)))) {
    collector->ignoredRouterKeys += 1;
    return;
  }

  set->keyCount += 1;
}

static void
hidBrailleSetValue (HidBrailleValue *value, const HidReportElement *element) {
  if (value->found) return;

  value->found = 1;
  value->identifier = element->reportIdentifier;
  value->reportType = element->reportType;
  value->bitOffset = element->bitOffset;
  value->bitSize = element->bitSize;
}

/* Accept the identifier as one wide field or as consecutive narrower ones,
 * e.g. sixteen one-byte elements.
 */
static void
hidBrailleAddIdentifier (HidBrailleValue *value, const HidReportElement *element) {
  if (!value->found) {
    hidBrailleSetValue(value, element);
    return;
  }

  if (element->reportIdentifier != value->identifier) return;
  if (element->reportType != value->reportType) return;
  if (element->bitOffset != (value->bitOffset + value->bitSize)) return;
  value->bitSize += element->bitSize;
}

static int
hidBrailleCollectElement (const HidReportElement *element, void *data) {
  HidBrailleCollector *collector = data;
  HidBrailleDescription *description = collector->description;

  {
    uint32_t *bits = NULL;

    switch (element->reportType) {
      case HID_ITM_Input:
        bits = &collector->inputBits[element->reportIdentifier];
        break;

      case HID_ITM_Output:
        bits = &collector->outputBits[element->reportIdentifier];
        break;

      case HID_ITM_Feature:
        bits = &collector->featureBits[element->reportIdentifier];
        break;

      default:
        break;
    }

    if (bits) {
      uint32_t end = element->bitOffset + element->bitSize;
      if (end > *bits) *bits = end;
    }
  }

  {
    unsigned char set;
    unsigned char number;

    if (hidBrailleGetKey(element, &set, &number)) {
      if (description->buttonCount < collector->buttonLimit) {
        HidBrailleButton *button = &description->buttons[description->buttonCount++];

        button->identifier = element->reportIdentifier;
        button->bitOffset = element->bitOffset;
        button->set = set;
        button->number = number;
      }

      return 1;
    }
  }

  if (element->usagePage != HID_UPG_Braille) return 1;

  if (element->usage == HID_USG_BRL_ScreenReaderIdentifier) {
    if (element->reportType != HID_ITM_Input) {
      hidBrailleAddIdentifier(&description->screenReaderIdentifier, element);
    }

    return 1;
  }

  // Only the identifier may be wider than a HidUnsignedValue.
  if (element->bitSize > HID_VALUE_BITS_LIMIT) return 1;

  switch (element->usage) {
    case HID_USG_BRL_8DotCell:
    case HID_USG_BRL_6DotCell:
      if (element->reportType == HID_ITM_Output) {
        hidBrailleAddCell(
          collector, element,
          ((element->usage == HID_USG_BRL_8DotCell)? 8: 6)
        );
      }

      break;

    case HID_USG_BRL_RouterKey:
    case HID_USG_BRL_RowRouterKey:
      if (element->reportType == HID_ITM_Input) {
        hidBrailleAddRouterKey(collector, element);
      }

      break;

    case HID_USG_BRL_CellCount:
      if (element->reportType != HID_ITM_Output) {
        hidBrailleSetValue(&description->cellCount, element);
      }

      break;

    default:
      break;
  }

  return 1;
}

static int
hidBrailleTestIdentifiers (const HidItemsDescriptor *items) {
  const unsigned char *nextByte = items->bytes;
  size_t bytesLeft = items->count;

  while (bytesLeft) {
    HidItem item;
    if (!hidNextItem(&item, &nextByte, &bytesLeft)) break;
    if (item.tag == HID_ITM_ReportID) return 1;
  }

  return 0;
}

static void
hidBrailleSetInputSizes (HidBrailleCollector *collector) {
  HidBrailleDescription *description = collector->description;

  for (unsigned int identifier=0; identifier<=UINT8_MAX; identifier+=1) {
    uint32_t bits = collector->inputBits[identifier];
    if (!bits) continue;

    size_t bytes = (bits + 7) / 8;
    if (description->identifiersUsed) bytes += 1;

    if (bytes > UINT16_MAX) {
      logMessage(LOG_WARNING,
        "HID input report too large: %02X: %"PRIsize, identifier, bytes
      );

      continue;
    }

    description->inputSizes[identifier] = bytes;
  }
}

/* Size the report of an output or feature value up to its furthest field.
 * Always count the identifier byte (see hid_braille.h).
 */
static void
hidBrailleSetValueReportSize (
  const HidBrailleCollector *collector, HidBrailleValue *value
) {
  const uint32_t *bits;

  if (!value->found) return;

  switch (value->reportType) {
    case HID_ITM_Output:
      bits = collector->outputBits;
      break;

    case HID_ITM_Feature:
      bits = collector->featureBits;
      break;

    default:
      return;
  }

  value->reportSize = ((bits[value->identifier] + 7) / 8) + 1;
}

HidBrailleDescription *
hidBrailleNewDescription (const HidItemsDescriptor *items) {
  unsigned int buttonCount = 0;
  if (!hidWalkReportElements(items, hidBrailleCountButtons, &buttonCount)) return NULL;

  HidBrailleDescription *description;
  size_t size = sizeof(*description);
  size += ARRAY_SIZE(description->buttons, buttonCount);

  if (!(description = malloc(size))) {
    logMallocError();
    return NULL;
  }

  memset(description, 0, size);
  description->identifiersUsed = hidBrailleTestIdentifiers(items);

  HidBrailleCollector collector = {
    .description = description,
    .buttonLimit = buttonCount
  };

  if (!hidWalkReportElements(items, hidBrailleCollectElement, &collector)) {
    free(description);
    return NULL;
  }

  hidBrailleSetInputSizes(&collector);
  hidBrailleSetValueReportSize(&collector, &description->screenReaderIdentifier);

  if (collector.ignoredCells) {
    logMessage(LOG_WARNING,
      "HID braille cells ignored: %u", collector.ignoredCells
    );
  }

  if (collector.ignoredRouterKeys) {
    logMessage(LOG_WARNING,
      "HID braille router keys ignored: %u", collector.ignoredRouterKeys
    );
  }

  HidBrailleCells *cells = &description->cells;

  if (!cells->cellCount) {
    logMessage(LOG_WARNING, "no HID braille cells");
    free(description);
    return NULL;
  }

  if (cells->cellCount > HID_BRL_CELL_LIMIT) {
    logMessage(LOG_WARNING,
      "too many HID braille cells: %u", cells->cellCount
    );

    cells->cellCount = HID_BRL_CELL_LIMIT;
  }

  /* Size the report up to its furthest field. The cells may not be its only
   * field. Always count the identifier byte (see hid_braille.h).
   */
  cells->reportSize = ((collector.outputBits[cells->identifier] + 7) / 8) + 1;

  return description;
}

void
hidBrailleDestroyDescription (HidBrailleDescription *description) {
  if (description) free(description);
}

static const char *
hidBrailleGetReportTypeName (HidItemTag reportType) {
  switch (reportType) {
    case HID_ITM_Input:   return "In";
    case HID_ITM_Output:  return "Out";
    case HID_ITM_Feature: return "Ftr";
    default:              return "?";
  }
}

int
hidBrailleListDescription (
  const HidBrailleDescription *description,
  HidBrailleDescriptionLister *listLine, void *data
) {
  char line[0X80];

  {
    const HidBrailleCells *cells = &description->cells;

    STR_BEGIN(line, sizeof(line));
    STR_PRINTF(
      "Braille Cells: Rpt:%02X Off:%"PRIu32 " Siz:%"PRIu32 " Cnt:%u Dots:%u Len:%"PRIsize,
      cells->identifier, cells->bitOffset, cells->bitSize,
      cells->cellCount, cells->dots, cells->reportSize
    );
    STR_END;

    if (!listLine(line, data)) return 0;
  }

  for (unsigned int index=0; index<description->routerSetCount; index+=1) {
    const HidBrailleRouterSet *set = &description->routerSets[index];

    STR_BEGIN(line, sizeof(line));
    STR_PRINTF(
      "Braille Router Set: %s: Rpt:%02X Off:%"PRIu32 " Siz:%"PRIu32 " Cnt:%u",
      hidBrailleGetUsageName(set->usage),
      set->identifier, set->bitOffset, set->bitSize, set->keyCount
    );
    STR_END;

    if (!listLine(line, data)) return 0;
  }

  for (unsigned int index=0; index<description->buttonCount; index+=1) {
    const HidBrailleButton *button = &description->buttons[index];

    STR_BEGIN(line, sizeof(line));

    if (button->set == HID_BRL_KEYS_Buttons) {
      const char *name = hidBrailleGetUsageName(hidBrailleButtonUsage(button->number));
      STR_PRINTF("Braille Button: %s:", (name? name: "?"));
    } else {
      STR_PRINTF(
        "Braille Control: %s.%u:",
        hidBrailleGetKeySetName(button->set), button->number + 1
      );
    }

    STR_PRINTF(
      " Rpt:%02X Off:%"PRIu32 " Key:%u",
      button->identifier, button->bitOffset, button->number
    );

    STR_END;
    if (!listLine(line, data)) return 0;
  }

  {
    typedef struct {
      const char *label;
      const HidBrailleValue *value;
    } ValueEntry;

    const ValueEntry valueTable[] = {
      { .label = "Cell Count",
        .value = &description->cellCount
      },

      { .label = "Screen Reader Identifier",
        .value = &description->screenReaderIdentifier
      },
    };

    const ValueEntry *entry = valueTable;
    const ValueEntry *end = entry + ARRAY_COUNT(valueTable);

    while (entry < end) {
      const HidBrailleValue *value = entry->value;

      if (value->found) {
        STR_BEGIN(line, sizeof(line));

        STR_PRINTF(
          "Braille %s: Rpt:%02X %s Off:%"PRIu32 " Siz:%"PRIu32,
          entry->label, value->identifier,
          hidBrailleGetReportTypeName(value->reportType),
          value->bitOffset, value->bitSize
        );

        if (value->reportSize) STR_PRINTF(" Len:%"PRIsize, value->reportSize);
        STR_END;

        if (!listLine(line, data)) return 0;
      }

      entry += 1;
    }
  }

  for (unsigned int identifier=0; identifier<=UINT8_MAX; identifier+=1) {
    size_t size = description->inputSizes[identifier];
    if (!size) continue;

    STR_BEGIN(line, sizeof(line));
    STR_PRINTF(
      "Braille Input Report: Rpt:%02X Len:%"PRIsize, identifier, size
    );
    STR_END;

    if (!listLine(line, data)) return 0;
  }

  return 1;
}

static int
hidBrailleLogLine (const char *line, void *data) {
  return logMessage(LOG_CATEGORY(HID_IO), "%s", line);
}

void
hidBrailleLogDescription (const HidBrailleDescription *description) {
  hidBrailleListDescription(description, hidBrailleLogLine, NULL);
}

int
hidBrailleMakeCellsReport (
  const HidBrailleDescription *description,
  const unsigned char *cells, unsigned int count,
  unsigned char *report, size_t size
) {
  const HidBrailleCells *field = &description->cells;

  if (size < field->reportSize) {
    logMessage(LOG_WARNING,
      "HID braille cells report buffer too small: %"PRIsize, size
    );

    return 0;
  }

  memset(report, 0, size);
  report[0] = field->identifier;
  unsigned char *data = report + 1;

  if (count > field->cellCount) count = field->cellCount;

  for (unsigned int index=0; index<count; index+=1) {
    unsigned char cell = cells[index];
    if (field->dots == 6) cell &= 0X3F;

    hidSetReportBits(
      data, field->bitOffset + (index * field->bitSize),
      field->bitSize, cell
    );
  }

  return 1;
}

int
hidBrailleDecodeInput (
  const HidBrailleDescription *description,
  const unsigned char *report, size_t size,
  HidBrailleInput *input
) {
  HidReportIdentifier identifier = 0;

  if (description->identifiersUsed) {
    if (!size) return 0;
    identifier = *report++;
    size -= 1;
  }

  size_t bits = size * 8;

  for (unsigned int index=0; index<description->buttonCount; index+=1) {
    const HidBrailleButton *button = &description->buttons[index];
    if (button->identifier != identifier) continue;
    if ((button->bitOffset + 1) > bits) continue;

    uint32_t *keys = &input->keys[button->set];
    uint32_t bit = UINT32_C(1) << button->number;

    if (hidGetReportBits(report, button->bitOffset, 1)) {
      *keys |= bit;
    } else {
      *keys &= ~bit;
    }
  }

  // Steer the cursor with the first router set only.
  if (description->routerSetCount) {
    const HidBrailleRouterSet *set = &description->routerSets[0];

    if (set->identifier == identifier) {
      unsigned int keyCount = set->keyCount;
      if (keyCount > HID_BRL_CELL_LIMIT) keyCount = HID_BRL_CELL_LIMIT;

      for (unsigned int key=0; key<keyCount; key+=1) {
        uint32_t offset = set->bitOffset + (key * set->bitSize);
        if ((offset + set->bitSize) > bits) break;

        unsigned char *byte = &input->routerKeys[key / 8];
        unsigned char mask = 1 << (key % 8);

        if (hidGetReportBits(report, offset, set->bitSize)) {
          *byte |= mask;
        } else {
          *byte &= ~mask;
        }
      }
    }
  }

  {
    const HidBrailleValue *value = &description->cellCount;

    if (value->found && (value->identifier == identifier)
     && (value->reportType == HID_ITM_Input)
     && ((value->bitOffset + value->bitSize) <= bits)) {
      input->cellCount = hidGetReportBits(report, value->bitOffset, value->bitSize);
      input->haveCellCount = 1;
    }
  }

  return 1;
}

int
hidBrailleParseIdentifier (
  const char *string,
  unsigned char identifier[HID_BRL_IDENTIFIER_BYTES]
) {
  static const char digits[] = "0123456789abcdef";
  unsigned int count = 0;

  memset(identifier, 0, HID_BRL_IDENTIFIER_BYTES);

  while (*string) {
    char character = tolower((unsigned char)*string++);
    if (character == '-') continue;

    const char *digit = strchr(digits, character);
    if (!digit || !character) return 0;
    if (count == (HID_BRL_IDENTIFIER_BYTES * 2)) return 0;

    unsigned char value = digit - digits;
    if (!(count % 2)) value <<= 4;
    identifier[count / 2] |= value;
    count += 1;
  }

  return count == (HID_BRL_IDENTIFIER_BYTES * 2);
}

int
hidBrailleMakeIdentifierReport (
  const HidBrailleDescription *description,
  const unsigned char identifier[HID_BRL_IDENTIFIER_BYTES],
  unsigned char *report, size_t size
) {
  const HidBrailleValue *value = &description->screenReaderIdentifier;

  if (!value->found) {
    logMessage(LOG_WARNING, "no HID braille screen reader identifier");
    return 0;
  }

  if (value->bitSize != HID_BRL_IDENTIFIER_BITS) {
    logMessage(LOG_WARNING,
      "HID braille screen reader identifier not %u bits: %"PRIu32,
      HID_BRL_IDENTIFIER_BITS, value->bitSize
    );

    return 0;
  }

  if (size < value->reportSize) {
    logMessage(LOG_WARNING,
      "HID braille screen reader identifier report buffer too small: %"PRIsize,
      size
    );

    return 0;
  }

  memset(report, 0, size);
  report[0] = value->identifier;
  unsigned char *data = report + 1;

  // The last byte of the UUID is the least significant one.
  for (unsigned int index=0; index<HID_BRL_IDENTIFIER_BYTES; index+=1) {
    hidSetReportBits(
      data, value->bitOffset + (index * 8), 8,
      identifier[HID_BRL_IDENTIFIER_BYTES - 1 - index]
    );
  }

  return 1;
}
