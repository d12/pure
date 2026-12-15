#!/bin/sh
# Regenerates apps/crux/schema.pure and apps/crux/shapes.pure from a checkout of Crux (read-only), by default ../crux-app.
# The tables are Crux's own (db/schema.rb) plus the indexes the port's queries need (--clause); the shapes are the JSON
# the React app expects (app/javascript/types/serializers.generated.ts).
# CRUX_ROUTES_SKIP (required, never committed: other apps' names) leaves out every column whose name matches it.
set -e
: "${CRUX_ROUTES_SKIP:?set CRUX_ROUTES_SKIP (a regex of names that must not be committed)}"
CRUX=${CRUX:-../crux-app}
cd "$(dirname "$0")/../.."
python3 tools/railsschema.py "$CRUX/db/schema.rb" -o apps/crux/schema \
  --only data_exports,gym_requests,push_permission_reports,climb_beta_subscriptions,users,gyms,gym_walls,climbs,sends,gym_follows,gym_admins,gym_grades,climb_tags,climb_tags_climbs,gym_slug_redirects,site_configurations,climb_attempts,climb_sessions,notifications,climb_ratings,climb_grade_proposals,private_comments,climb_comments,comment_replies,fist_bumps,activity_feed_items,climb_lists,climb_list_climbs,account_deletion_requests,user_blocks,api_keys,community_leaderboard_point_events,idempotency_keys,gym_subscriptions,climb_angle_grades,teams,team_memberships,team_guardianships,team_safeguarding_events,minor_profile_defaults,gym_foot_rules,gym_info_pages,gym_info_page_views,active_users,wall_photos,gym_wall_changes,climb_merges,hold_mappings,active_climb_activations,webhook_registrations,webhook_deliveries,free_tier_climb_allowances,team_groups,team_group_memberships,team_events,team_assignments,team_registrations,team_registration_athletes,team_waivers,team_invitations,team_medical_infos,team_conversations,team_messages,team_waiver_versions,team_waiver_signatures,team_conversation_members,team_message_reports,team_message_revisions,team_message_images,team_chats,team_chat_members,team_chat_messages,team_chat_message_revisions,team_medical_events,team_assignment_items,team_assignment_targets,team_child_consents,team_assignment_feels,team_assignment_logs,team_assignment_notes,team_assignment_note_reads,team_assignment_note_revisions,team_assignment_resources,team_exercises,team_reminders,team_resources,team_guardianship_endings,hold_prediction_requests,hold_scan_edits,competitions,competition_divisions,competition_problems,competition_registrations,competition_results,competition_score_changes,competition_notifications,team_fees,team_charges,team_charge_payments,team_dues_price_changes,team_dues_undos,team_online_payments,gym_payout_accounts,gym_payments_terms_acceptances,team_event_rsvps,team_event_attendances,team_event_slots,team_event_slot_signups,team_calendar_feeds,team_athlete_notes,team_announcements,team_announcement_reads,team_registration_submissions,team_resource_views \
  --drop-match "$CRUX_ROUTES_SKIP" ${CRUX_DROP:-} --opt climbs.description --opt climbs.cloudflare_image_id --opt competitions.description --opt competitions.rules --opt competition_divisions.description --opt idempotency_keys.response_body --drop hold_prediction_requests.image \
  --opt hold_scan_edits.base --opt hold_scan_edits.model_version --opt hold_scan_edits.prediction_json --opt hold_scan_edits.prediction_scores --opt hold_scan_edits.saved_holds --opt hold_scan_edits.previous_digest --opt hold_scan_edits.kept --opt hold_scan_edits.drawn --opt hold_scan_edits.deleted --opt hold_scan_edits.edited --opt hold_scan_edits.editor_version --opt hold_scan_edits.payload_error \
  --clause 'users=(index by-login provider uid)' \
  --clause 'users=(index by-email email)' \
  --clause 'team_resource_views=(index by-res team_resource_id)' \
  --clause 'gyms=(search by-search name location)' \
  --clause 'climbs=(index by-list gym_id active climb_type)' \
  --clause 'climbs=(index by-wall-active gym_wall_id active)' \
  --clause 'climbs=(rollup sends-at (by gym_id) (sum sends_count))' \
  --clause 'sends=(index by-user-climb user_id climb_id)' \
  --clause 'climb_sessions=(index by-user user_id)' \
  --clause 'climb_attempts=(index by-climb climb_id)' \
  --clause 'climbs=(index by-gym gym_id)' \
  --clause 'climbs=(index by-poster poster_id climb_type)' \
  --clause 'climbs=(index by-poster-all poster_id)' --clause 'climb_comments=(index by-user-all user_id)' --clause 'private_comments=(index by-user-all user_id)' --clause 'climb_attempts=(index by-user-all user_id)' --clause 'data_exports=(index by-gym gym_id) (index by-user user_id)' --clause 'active_climb_activations=(index by-gym gym_id)' \
  --clause 'notifications=(index by-post post_type post_id)' \
  --clause 'private_comments=(index by-subject-user subject_type subject_id user_id)' \
  --clause 'private_comments=(index by-user-attachment user_id cloudflare_attachment_type)' \
  --clause 'fist_bumps=(index by-subject-user subject_type subject_id user_id)' \
  --clause 'climb_comments=(index by-user-attachment user_in_attachment_id cloudflare_attachment_type)' \
  --clause 'user_blocks=(index by-blocker blocker_id)' \
  --clause 'climb_angle_grades=(index by-climb climb_id)' \
  --clause 'teams=(index by-gym gym_id)' \
  --clause 'team_group_memberships=(index by-group team_group_id)' \
  --clause 'team_events=(index by-team team_id)' \
  --clause 'team_messages=(index by-conv team_conversation_id)' \
  --clause 'team_announcement_reads=(index by-ann team_announcement_id)' \
  --clause 'team_chat_messages=(index by-team team_id)' \
  --clause 'team_safeguarding_events=(index by-team team_id)' \
  --clause 'team_medical_events=(index by-athlete athlete_membership_id) (index by-team team_id)' \
  --clause 'team_waiver_versions=(index by-waiver team_waiver_id)' \
  --clause 'team_message_reports=(index by-message team_message_id)' \
  --clause 'climbs=(index by-team team_id)' \
  --clause 'team_memberships=(index by-team team_id)' \
  --clause 'team_guardianships=(index by-guardian guardian_membership_id)' \
  --clause 'team_safeguarding_events=(index by-subject subject_membership_id)' \
  --clause 'gym_wall_changes=(index by-gym gym_id)' \
  --clause 'wall_photos=(index by-gym gym_id)' \
  --clause 'hold_scan_edits=(index by-photo wall_photo_id)' \
  --clause 'hold_mappings=(index by-from from_photo_id)' \
  --clause 'team_assignments=(index by-team team_id)' \
  --clause 'team_assignment_items=(index by-assignment team_assignment_id)' \
  --clause 'team_assignment_targets=(index by-assignment team_assignment_id)' \
  --clause 'team_assignment_feels=(index by-assignment team_assignment_id)' \
  --clause 'team_assignment_logs=(index by-item team_assignment_item_id)' \
  --clause 'team_assignment_notes=(index by-assignment team_assignment_id)' \
  --clause 'team_assignment_note_revisions=(index by-note team_assignment_note_id)' \
  --clause 'team_assignment_resources=(index by-assignment team_assignment_id)' --clause 'team_child_consents=(index by-team team_id)' \
  --clause 'team_reminders=(index by-subject subject_type subject_id) (index by-athlete athlete_membership_id)' \
  --clause 'team_resources=(index by-team team_id)' \
  --clause 'team_exercises=(index by-team team_id)' \
  --clause 'team_assignment_note_reads=(index by-user user_id)' \
  --clause 'team_assignment_logs=(index by-athlete athlete_membership_id)' \
  --clause 'team_assignment_notes=(index by-athlete athlete_membership_id)' \
  --clause 'team_assignment_feels=(index by-athlete athlete_membership_id)' \
  --clause 'team_athlete_notes=(index by-athlete athlete_membership_id)' --clause 'team_event_rsvps=(index by-event team_event_id)' --clause 'team_event_attendances=(index by-event team_event_id) (index by-athlete athlete_membership_id)' --clause 'team_event_slot_signups=(index by-slot team_event_slot_id)' --clause 'competitions=(index by-gym gym_id)' --clause 'team_events=(index by-competition competition_id)'
python3 tools/tsshapes.py "$CRUX/app/javascript/types/serializers.generated.ts" -o apps/crux/shapes.pure --num SerializedClimb.rating --num SerializedTeamAssignmentItem.load --num SerializedClimb.image_focus_point_x --num SerializedClimb.image_focus_point_y \
  --plain-id SerializedGymGrade --num SerializedCompetitionProblem.top_points --num SerializedCompetitionProblem.zone_points --num SerializedCompetitionProblem.flash_points --num SerializedCompetitionProblem.attempt_penalty --num SerializedCompetitionLeaderboardRow.score --num SerializedCompetitionClimbScore.points --opt SerializedCompetition.description --opt SerializedCompetition.rules --opt SerializedCompetitionDivision.description --null SerializedTeamMessage.created_at --opt SerializedClimb.description --opt SerializedClimb.cloudflare_image_id --opt SerializedUser.last_pestered_about_patreon_at --opt SerializedUser.notified_about_sticker_giveaway_at --optional SerializedClimbComment.user_id --optional SerializedCommentReply.user_id --present SerializedCurrentUser.last_pestered_about_patreon_at --present SerializedCurrentUser.notified_about_sticker_giveaway_at \
  SerializedCurrentUser SerializedUser SerializedGym SerializedCurrentGym SerializedClimb SerializedSend SerializedClimbTag SerializedSiteConfiguration SerializedGymWall SerializedSessionHistoryEntry SerializedPrivateComment SerializedClimbComment SerializedCommentReply SerializedActivityFeedItem SerializedClimbList SerializedBadgedClimb SerializedTeam SerializedTeamGroup SerializedTeamViewerAthlete SerializedTeamMembership SerializedTeamGuardianship SerializedTeamInvitation SerializedTeamCoGuardian SerializedTeamConversation SerializedTeamConversationParticipant SerializedTeamMessage SerializedTeamMessageImage SerializedTeamChat SerializedTeamChatMember SerializedTeamChatMessage SerializedTeamMedicalInfo SerializedTeamMedicalContact SerializedTeamMedicalMine SerializedTeamMedicalAccess SerializedTeamMedicalSheetRow SerializedTeamAssignment SerializedTeamAssignmentCell SerializedTeamAssignmentClimb SerializedTeamAssignmentFeel SerializedTeamAssignmentItem SerializedTeamAssignmentLog SerializedTeamAssignmentNote SerializedTeamAssignmentProgress SerializedTeamAssignmentTarget SerializedTeamExercise SerializedCompetition SerializedCompetitionDivision SerializedCompetitionProblem SerializedCompetitionRegistration SerializedCompetitionTeam SerializedCompetitionLeaderboardDivision SerializedCompetitionLeaderboardRow SerializedCompetitionClimbScore SerializedTeamEvent SerializedTeamEventCounts SerializedTeamEventAttendanceCounts SerializedTeamEventViewerRsvp SerializedTeamEventSeries SerializedTeamEventCompetition SerializedTeamEventAthlete SerializedTeamEventAttendee SerializedTeamEventSpan SerializedTeamAttendanceSummary SerializedTeamEventSlot SerializedTeamEventSlotSignup SerializedTeamEventSlotPerson SerializedTeamEventSlotSummary SerializedTeamEventOpenSlot
