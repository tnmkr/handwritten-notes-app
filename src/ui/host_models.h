#pragma once

namespace Rml {
class Context;
}

class PenService;

// Registers the C++-backed `pen` RmlUi data model on the context. Getters and
// setters project PenService; service changes dirty only the changed variables.
void BindPenModel(Rml::Context& context, PenService& pen);
