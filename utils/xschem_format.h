#pragma once



#include "enums.h"



#include <string>
#include <utility>



namespace room::xschem {



constexpr const char *kPropSourcePath = "editor.sourcePath";

constexpr const char *kPropSourceExt = "editor.sourceExt";
/*! Wire shapes: position of the N record in the source file, so exports keep wire order. */
constexpr const char *kPropWireIndex = "editor.xschem.wireIndex";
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



} // namespace room::xschem

