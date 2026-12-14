#!/bin/sh
# Regenerates apps/crux/schema.pure and apps/crux/shapes.pure from a checkout of Crux (read-only), by default ../crux-app.
# The tables are Crux's own (db/schema.rb) plus the indexes the port's queries need (--clause); the shapes are the JSON
# the React app expects (app/javascript/types/serializers.generated.ts).
set -e
CRUX=${CRUX:-../crux-app}
cd "$(dirname "$0")/../.."
python3 tools/railsschema.py "$CRUX/db/schema.rb" -o apps/crux/schema \
  --only users,gyms,gym_walls,climbs,sends,gym_follows,gym_admins,gym_grades,climb_tags,climb_tags_climbs,gym_slug_redirects,site_configurations,climb_attempts,climb_sessions,notifications \
  ${CRUX_DROP:-} \
  --clause 'users=(index by-login provider uid)' \
  --clause 'gyms=(search by-search name location)' \
  --clause 'climbs=(index by-list gym_id active climb_type)' \
  --clause 'climbs=(index by-wall-active gym_wall_id active)' \
  --clause 'climbs=(rollup sends-at (by gym_id) (sum sends_count))' \
  --clause 'sends=(index by-user-climb user_id climb_id)' \
  --clause 'climb_sessions=(index by-user user_id)' \
  --clause 'climbs=(index by-poster poster_id climb_type)'
python3 tools/tsshapes.py "$CRUX/app/javascript/types/serializers.generated.ts" -o apps/crux/shapes.pure \
  SerializedCurrentUser SerializedUser SerializedGym SerializedCurrentGym SerializedClimb SerializedSend SerializedClimbTag SerializedSiteConfiguration SerializedGymWall SerializedSessionHistoryEntry
