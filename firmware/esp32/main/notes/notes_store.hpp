// The note tree on the card: `notes/{pending,sent,failed}/<note_id>/` with a
// `recording.wav` and a `note.json` (spec §7.2). The class is plain POSIX file
// work, so the host tests drive it against a temp directory and the device
// against `/sdcard`; the mount itself belongs to sd_mount.
//
// Durability rules the caller relies on:
//   - a note exists only once its `note.json` is renamed into place, so a
//     power cut never leaves a half-written note that looks complete;
//   - the audio is written as `recording.wav.part` and renamed before the
//     metadata, in that order.
//   - deleting a note removes the audio before `note.json`, so a power cut
//     mid-delete leaves at most a folder with no metadata, never a note.json
//     whose audio is already gone.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "notes_queue.hpp"

namespace hgp::notes {

enum class NoteState : uint8_t { Pending, Sent, Failed };

const char* state_name(NoteState state);

class Store {
 public:
  // `root` is "/sdcard/notes" on the device; tests point it at a temp dir.
  explicit Store(std::string root = "/sdcard/notes") : root_(std::move(root)) {}

  const std::string& root() const { return root_; }
  void set_root(std::string root) { root_ = std::move(root); }

  // Creates the three state folders. False when the card is not mounted or
  // not writable: the caller reports "no card" and tries again later.
  bool ensure();

  std::string state_dir(NoteState state) const;
  std::string note_dir(NoteState state, std::string_view id) const;
  std::string audio_path(NoteState state, std::string_view id) const;
  std::string meta_path(NoteState state, std::string_view id) const;

  // pending/<id>/ — created empty before the first sample is written.
  bool create_note(std::string_view id, std::string& error);

  bool read_meta(std::string_view id, Meta& out);
  // Written to note.json.part, flushed, then renamed: the commit marker.
  bool write_meta(std::string_view id, const Meta& meta, std::string& error);

  // Ascending directory names (note ids are time-sortable).
  std::vector<std::string> list(NoteState state) const;
  // Pending notes that carry a note.json, oldest first.
  std::vector<std::string> pending_ids() const;
  // Notes in `state` that carry a note.json: the count the queue can act on.
  std::vector<std::string> ids_with_meta(NoteState state) const;
  uint32_t count(NoteState state) const;
  // A folder without note.json is a commit that a power cut interrupted. This is
  // the pass at boot that settles them: a folder with audio and no note.json gets
  // its metadata rebuilt (so a real recording is not stranded), and a folder with
  // neither is removed. Returns how many were repaired and how many dropped.
  struct Recover { uint32_t repaired = 0; uint32_t dropped = 0; };
  Recover recover();
  // Bytes of the audio waiting under pending/ (about what the queue weighs).
  uint32_t pending_bytes() const;
  // Bytes of one note's `recording.wav`, 0 when the file is missing or empty.
  // `plan_upload()` decides what that means for the queue.
  uint64_t audio_bytes(NoteState state, std::string_view id) const;
  // One slice of a note's audio, for pulling a note off the card when the radio
  // cannot reach the ingest host. Returns the bytes read; 0 at or past the end.
  size_t read_audio_slice(NoteState state, std::string_view id, uint64_t offset, void* out,
                          size_t len);
  // Free bytes on the volume the note tree lives on. False when the volume will
  // not say (no card, an unmounted tree, a call the platform does not have), in
  // which case the caller must not read the 0 as "the card is full". On the host
  // this is POSIX `statvfs`; on the device it is `esp_vfs_fat_info`, because the
  // ESP-IDF FAT VFS implements no statvfs. Both answer the volume's own count,
  // which is what keeps the recording's budget testable on the host.
  bool free_bytes(uint64_t& out) const;

  bool move(std::string_view id, NoteState from, NoteState to);
  // Removes a note's files and folder (a commit that failed halfway).
  bool discard(NoteState state, std::string_view id);
  // Where `id` lives right now: the first of pending/, failed/, sent/ whose
  // folder exists (a folder counts even without its note.json: a recording
  // that died before the commit still has to be deletable).
  bool locate(std::string_view id, NoteState& out) const;
  // `notes delete <id>`: removes the note wherever locate() finds it. The
  // audio goes first, then `note.json`, then the folder, mirroring the write
  // order, so a power cut cannot leave a note.json pointing at missing audio.
  // False for an id that is not on the card (or one that is not a plain
  // directory name): the console then answers "unknown note".
  bool erase(std::string_view id, NoteState* found = nullptr);
  // `notes delete --failed`: empties failed/. Returns how many notes went.
  uint32_t erase_failed();
  // The menu's `Wipe notes`: every note in every state, and nothing else. The
  // settings are NVS, not the card, so they survive - and the three state
  // folders stay, so the store is usable the moment the wipe returns. Returns
  // how many notes were removed.
  //
  // `progress` is called with (done, total) once before the first note and then
  // after each one, so a caller can put an honest count on the glass instead of
  // a spinner. The total is known up front: every folder is listed before the
  // first removal. A false return stops the walk (the caller is shutting down);
  // the notes already gone stay gone, and the count returned is what was erased.
  using WipeProgress = std::function<bool(uint32_t done, uint32_t total)>;
  uint32_t wipe(const WipeProgress& progress = {});
  // Keeps the newest `keep` entries under sent/ (spec §7.2: prune over 500).
  uint32_t prune_sent(size_t keep = 500);
  // What `notes prune` swept, by state.
  struct PruneCounts {
    uint32_t sent = 0;     // sent/ entries past `keep`
    uint32_t pending = 0;  // pending/ notes with no audio
    uint32_t failed = 0;   // failed/ notes with no audio
    uint32_t total() const { return sent + pending + failed; }
  };
  // `notes prune`: sent/ down to `keep_sent`, and every empty row out of
  // pending/ and failed/. "Empty" is the uploader's own no-audio line
  // (kMinAudioBytes): a recording that is missing, zero-length, or nothing but
  // its 44-byte WAV header. Nothing that holds audio is touched, so a note the
  // hub might still take survives. An id that lives in more than one state is
  // only removed from the first state that holds it (pending, then failed), the
  // same rule erase() uses.
  PruneCounts prune_notes(size_t keep_sent = 500);

 private:
  bool make_dir(const std::string& path);
  bool exists(const std::string& path) const;

  std::string root_;
};

}  // namespace hgp::notes
