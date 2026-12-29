#include "ui/host_models.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/DataModelHandle.h>
#include <RmlUi/Core/Event.h>

#include "app/pen_service.h"

void BindPenModel(Rml::Context& context, PenService& pen) {
  Rml::DataModelConstructor ctor = context.CreateDataModel("pen");
  if (!ctor) return;
  Rml::DataModelHandle model = ctor.GetModelHandle();

  // Service change -> dirty only changed variables -> bound views refresh in
  // the next Context::Update(). Works for every document and plugin.
  pen.Subscribe([model](const PenService::State& before,
                        const PenService::State& after) mutable {
    if (before.size != after.size) model.DirtyVariable("size_px");
    if (before.color_index != after.color_index)
      model.DirtyVariable("color_index");
    if (before.tip != after.tip) model.DirtyVariable("tip");
    if (before.pressure_enabled != after.pressure_enabled) {
      model.DirtyVariable("pressure_enabled");
    }
  });

  // Getters project the service; setters (used by data-value="size_px") call
  // the service, which rebuilds the Ink brush in C++.
  ctor.BindFunc(
      "size_px", [&pen](Rml::Variant& out) { out = pen.state().size; },
      [&pen](const Rml::Variant& in) { pen.SetSize(in.Get<int>()); });
  ctor.BindFunc(
      "color_index",
      [&pen](Rml::Variant& out) { out = pen.state().color_index; },
      [&pen](const Rml::Variant& in) { pen.SetColorIndex(in.Get<int>()); });
  ctor.BindFunc(
      "tip",
      [&pen](Rml::Variant& out) { out = static_cast<int>(pen.state().tip); },
      [&pen](const Rml::Variant& in) {
        pen.SetTip(static_cast<PenTip>(in.Get<int>()));
      });
  ctor.BindFunc(
      "pressure_enabled",
      [&pen](Rml::Variant& out) { out = pen.state().pressure_enabled; },
      [&pen](const Rml::Variant& in) {
        pen.SetPressureEnabled(in.Get<bool>());
      });

  // Standard controllers usable by any document with data-model="pen".
  ctor.BindEventCallback("select_tip", [&pen](Rml::DataModelHandle, Rml::Event&,
                                              const Rml::VariantList& args) {
    if (!args.empty()) pen.SetTip(static_cast<PenTip>(args[0].Get<int>()));
  });
  ctor.BindEventCallback(
      "select_color",
      [&pen](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        if (!args.empty()) pen.SetColorIndex(args[0].Get<int>());
      });
  ctor.BindEventCallback(
      "toggle_pressure",
      [&pen](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList&) {
        pen.SetPressureEnabled(!pen.state().pressure_enabled);
      });
}
