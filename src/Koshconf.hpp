/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file declares the koshconf file reader and writer, the preset file
 * text, and the binary KOSHCONF form that carries the settings to another
 * shell.
 */

#pragma once

#include "MimicMood.hpp"
#include "Options.hpp"
#include "base/ArrayList.hpp"
#include "base/Path.hpp"

namespace koshka {

inline constexpr StringView KOSHCONF_VARIABLE_NAME{"KOSHCONF"};

struct koshconf_setting
{
  const OptionDescriptor *option;
  String                  value;
};

struct koshconf_reading
{
  ArrayList<koshconf_setting> settings{heap_allocator()};
  ArrayList<String>           warnings{heap_allocator()};
  Maybe<String>               prompts[2];
};

fn
get_user_koshconf_path() throws -> Maybe<Path>;
/* $XDG_CONFIG_HOME/kosh/scripts/NAME, or None as for kosh.conf. */
fn
get_user_script_path(StringView name) throws -> Maybe<Path>;
fn
read_koshconf_text(StringView        text,
                   StringView        origin_name,
                   koshconf_reading &reading) throws -> void;
fn
read_koshconf_file(const Path &path, koshconf_reading &reading) throws
    -> void;
/* /etc/kosh/kosh.conf, the ProgramData file on Windows, or the debug
   override. The system rc.kosh lives in the same directory. */
fn
find_system_koshconf_path() throws -> Maybe<Path>;
fn
read_system_koshconf_file(const Path       &path,
                          koshconf_reading &reading) throws -> void;

fn
read_koshconf_blob(StringView encoded, koshconf_reading &reading) throws
    -> Maybe<StringView>;
fn
encode_koshconf_blob(const EvalContext &cxt) throws -> String;

fn
apply_koshconf_settings(EvalContext      &cxt,
                        koshconf_reading &reading,
                        option_origin     origin) throws -> void;

fn
parse_mood_list(StringView list, ArrayList<mimic_mood> &moods) throws
    -> Maybe<StringView>;
fn
find_koshconf_value_problem(const OptionDescriptor &option,
                            StringView              value) throws -> Maybe<String>;

pure fn
koshconf_option_takes_count(const OptionDescriptor &option) wontthrow -> bool;
fn
suggest_koshconf_option_name(StringView name) throws -> Maybe<String>;

fn
format_koshconf_line(const OptionDescriptor &option,
                     StringView              value) throws -> String;
fn
format_koshconf_display_line(const OptionDescriptor &option,
                             StringView              value) throws -> String;

fn
make_koshconf_preset(mimic_mood preset) throws -> String;
fn
make_koshconf_snapshot(const EvalContext &cxt) throws -> String;
/* If another writer already installed the file and replacement is disabled,
   write_koshconf_file() returns false. It uses the same directory lock as
   persist_koshconf_setting(). */
fn
write_koshconf_file(const Path &path,
                    StringView  contents,
                    bool        replace) throws -> bool;
fn
persist_koshconf_setting(const Path             &path,
                         const OptionDescriptor &option,
                         StringView              value) throws -> void;
/* replaces the file with a snapshot of the current settings and keeps every
   setting line whose option this build does not recognize. */
fn
persist_koshconf_snapshot(const Path        &path,
                          const EvalContext &cxt) throws -> void;

} /* namespace koshka */
