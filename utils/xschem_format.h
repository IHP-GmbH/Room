#pragma once



#include "enums.h"



#include <string>
#include <utility>



namespace room::xschem {



constexpr const char *kPropSourcePath = "editor.sourcePath";

constexpr const char *kPropSourceExt = "editor.sourceExt";
/*! Wire shapes: position of the N record in the source file, so exports keep wire order. */
constexpr const char *kPropWireIndex = "editor.xschem.wireIndex";
/*! Boxes of Xschem's layer 2 (graphs, images): position among the source file's layer 2 boxes, so
 *  exports keep their order (Xschem addresses graphs by it, e.g. `getprop rect 2 0`). */
constexpr const char *kPropBoxIndex = "editor.xschem.boxIndex";
/*! Boxes of Xschem's layer 5 (pins): position among the source file's layer 5 boxes, so exports keep
 *  their order (Xschem's @pinlist follows it, unless every pin has a sim_pinnumber). */
constexpr const char *kPropPinIndex = "editor.xschem.pinIndex";
/*! Views read with Xschem's symbols: instances keep Xschem's symbol references and exactly their
 *  attributes, and the exporter writes them back as stored (no Qucs mapping). */
constexpr const char *kPropXschemSymbols = "editor.xschem.symbols";

constexpr const char *kSectionPrefix = "section.";



ViewType viewTypeForExtension(const std::string &extension);

std::string extensionForViewType(ViewType viewType);



Orient orientFromXschem(int rotate, int mirror);

void xschemFromOrient(Orient orient, int &rotate, int &mirror);

// Where Xschem puts a symbol point (x, y) of an instance at (x0, y0) with `rotate` quarter turns
// and `mirror` (its ROTATION macro: mirror negates x first, then the turns apply).
std::pair<double, double> placeSymbolPoint(double x, double y, double x0, double y0, int rotate, int mirror);

// Numbers in Xschem files use '.' in every locale, but strtod follows the process locale (Qt apps
// set the user's, where "1.5" reads as 1). strtod as in the C locale, whatever the process set.
double strtodC(const char *text, char **end);
// std::stod as in the C locale: skips leading space and reads the longest number; throws
// std::invalid_argument when there is none and std::out_of_range when it does not fit.
double stodC(const std::string &text);
// A number ROOM stored as text, read whole in the C locale; throws std::invalid_argument naming
// the text when any of it is left over (e.g. "12,5" written in a comma locale).
double storedNumberC(const std::string &text);



} // namespace room::xschem

