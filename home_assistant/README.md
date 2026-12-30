# GC2 security dashboard

`gc2_security_dashboard.yaml` is a complete Lovelace raw configuration built
around the entities created by the `gc2_panel` custom integration.

Keep personal, household-specific dashboards in `home_assistant/private/`,
which is git-ignored, so entity IDs, people, and devices never reach the
public repository.

## What it does

- Finds the GC2 alarm and zones by integration, so it does not mix in old
  RTL_433 entities with similar names.
- Groups panel-programmed zones into doors, windows, motion, life safety, and
  water/environment sections.
- Removes the MAC-qualified GC2 device prefix from dashboard labels while
  retaining that identifier in Home Assistant's device registry.
- Shows battery, RF supervision, tamper, bypass, and trouble state on each zone
  card using the attributes already supplied by the integration.
- Elevates open/active and unhealthy zones into an Attention section.
- Lets an Attention-zone card bypass or restore its physical GC2 zone after an
  explicit confirmation; bypassed zones remain in Attention until restored.
- Presents a full-width alarm overview with live totals for active, bypassed,
  and unhealthy zones plus dedicated Stay, Away, and Disarm actions.
- Adds compact Auto Lock, Front Door, Garage Door, and Water Shutoff status
  controls to the alarm hero; selecting one opens its standard Home Assistant
  control dialog to prevent accidental unlock or valve actions.
- Shows the integration's dedicated alarm and zone event entities in Home
  Assistant's native Activity timeline. Supervisory-only updates, initial
  synchronization, and unavailable/available recovery transitions are omitted.
  The dashboard selects only the integration's `event` entities,
  excluding the raw binary sensors and their startup/supervisory updates.
  Card Mod colors ordinary/restored events Home Assistant blue, armed states green,
  active/open events amber, and alarm or environmental danger events red.
- Includes panel diagnostics and a GC2 chime/announcement volume preset
  dropdown for 0%, 10%, 25%, 50%, 75%, and 100%.
- Retains the locks, water shutoff, and lighting controls from the previous
  dashboard.

The zone lists are dynamic. New or renamed panel zones appear after the GC2
integration receives the updated panel inventory; the dashboard itself does
not need to be edited.

## Requirements

Install these three frontend cards from HACS:

1. **Button Card** (`custom-cards/button-card`)
2. **Auto Entities** (`thomasloven/lovelace-auto-entities`)
3. **Card Mod** (`thomasloven/lovelace-card-mod`)

HACS normally registers their dashboard resources automatically. Refresh the
browser after installing them.

## Install as a new UI-managed dashboard

1. In Home Assistant, open **Settings > Dashboards** and create a dashboard.
2. Open the new dashboard, select **Edit dashboard**, then open the three-dot
   menu and choose **Raw configuration editor**.
3. Replace the raw configuration with the contents of
   `gc2_security_dashboard.yaml` and save.
4. Refresh the page once so the custom cards load.

The view preserves the two Home Assistant user IDs from the previous YAML. Use
the visual editor's **Visibility** tab to add or remove users. Visibility is
presentation, not an authorization boundary; Home Assistant user permissions
remain the security control.

## Merge into an existing raw dashboard

Copy both of these pieces:

- the top-level `button_card_templates` block; and
- the `Security` item under `views`.

If the existing dashboard already has `button_card_templates`, merge the GC2
templates into that existing map instead of adding a second top-level key.

## More than one GC2

The dashboard shows every GC2 it finds, which is right for one panel. With two
or more, give each panel its own view so their zones and controls never mix:

1. Open the panel under **Settings > Devices & services > 2GIG GC2 Panel**. The
   device ID is the last part of the page's address.
2. In that panel's view, replace every `device: "*"` with
   `device: "<device ID>"`, and `{% set device = '*' %}` with
   `{% set device = '<device ID>' %}`.
3. Copy the view for each further panel, give it its own `title` and `path`,
   and use that panel's device ID.

The zone totals in the banner always count only the banner's own panel.

## Site-specific controls

GC2 alarm, zone, health, and volume entities are selected automatically. The
four locks/water controls and four lighting controls at the bottom intentionally
use the entity IDs from the previous dashboard. Edit or remove those tiles if
their entity IDs change.

## Visual language

- Blue/teal: armed or normal live status
- Amber: open/active or intentionally bypassed
- Red: alarm, tamper, supervision loss, low battery, or panel trouble
- Grey health icon: the panel has not reported that condition yet

Every zone card has three compact health icons for battery, RF supervision,
and tamper. A fourth shield-off icon appears while a zone is bypassed. Selecting
a zone opens its full Home Assistant details and history.
