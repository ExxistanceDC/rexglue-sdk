/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>

#include <rex/logging.h>
#include <rex/stream.h>
#include <rex/system/util/object_table.h>
#include <rex/system/xobject.h>
#include <rex/system/xthread.h>

namespace rex::system::util {

ObjectTable::ObjectTable() {}

ObjectTable::~ObjectTable() {
  Reset();
}

void ObjectTable::Reset() {
  auto global_lock = global_critical_region_.Acquire();

  // Take the table out first (a lookup then finds nothing), and release the objects without
  // table_mutex_: a destructor may come back into the table.
  ObjectTableEntry* table = nullptr;
  uint32_t capacity = 0;
  {
    std::unique_lock<std::shared_mutex> table_lock(table_mutex_);
    table = table_;
    capacity = table_capacity_;
    table_capacity_ = 0;
    last_free_entry_ = 0;
    table_ = nullptr;
  }

  // Release all objects.
  for (uint32_t n = 0; n < capacity; n++) {
    ObjectTableEntry& entry = table[n];
    if (entry.object) {
      entry.object->Release();
    }
  }

  free(table);
}

X_STATUS ObjectTable::FindFreeSlot(uint32_t* out_slot) {
  // Find a free slot: the next one after the slot handed out last (next fit), not the lowest free
  // one. A slot freed by a close is then not handed out again until the scan has gone round the
  // whole table, so a title's second close of a handle it already closed finds the slot empty and
  // fails (X_STATUS_INVALID_HANDLE), as a stale handle should. Reusing the slot at once let such a
  // close take out whatever object had just been given it: FM4 closed a handle twice and took
  // SpeechFacade's module entry this way, then called a null export.
  uint32_t slot = last_free_entry_;
  uint32_t scan_count = 0;
  while (scan_count < table_capacity_) {
    ObjectTableEntry& entry = table_[slot];
    if (!entry.object && slot != 0) {
      *out_slot = slot;
      last_free_entry_ = (slot + 1) % table_capacity_;
      return X_STATUS_SUCCESS;
    }
    scan_count++;
    slot = (slot + 1) % table_capacity_;
    if (slot == 0) {
      // Never allow 0 handles.
      scan_count++;
      slot++;
    }
  }

  // Table out of slots, expand.
  uint32_t new_table_capacity = std::max(16 * 1024u, table_capacity_ * 2);
  if (!Resize(new_table_capacity)) {
    return X_STATUS_NO_MEMORY;
  }

  // Never allow 0 handles.
  slot = std::max(last_free_entry_, 1u);
  last_free_entry_ = slot + 1;
  *out_slot = slot;

  return X_STATUS_SUCCESS;
}

bool ObjectTable::Resize(uint32_t new_capacity) {
  uint32_t new_size = new_capacity * sizeof(ObjectTableEntry);
  uint32_t old_size = table_capacity_ * sizeof(ObjectTableEntry);
  auto new_table = reinterpret_cast<ObjectTableEntry*>(realloc(table_, new_size));
  if (!new_table) {
    return false;
  }

  // Zero out new entries.
  if (new_size > old_size) {
    std::memset(reinterpret_cast<uint8_t*>(new_table) + old_size, 0, new_size - old_size);
  }

  last_free_entry_ = table_capacity_;
  table_capacity_ = new_capacity;
  table_ = new_table;

  return true;
}

X_STATUS ObjectTable::AddHandle(XObject* object, X_HANDLE* out_handle) {
  X_STATUS result = X_STATUS_SUCCESS;

  uint32_t handle = 0;
  {
    auto global_lock = global_critical_region_.Acquire();

    // Retain so long as the object is in the table (before a lookup can see it there).
    object->Retain();

    {
      std::unique_lock<std::shared_mutex> table_lock(table_mutex_);

      // Find a free slot.
      uint32_t slot = 0;
      result = FindFreeSlot(&slot);

      // Stash.
      if (XSUCCEEDED(result)) {
        ObjectTableEntry& entry = table_[slot];
        entry.object = object;
        entry.handle_ref_count = 1;
        handle = XObject::kHandleBase + (slot << 2);
        object->handles().push_back(handle);
      }
    }

    if (XSUCCEEDED(result)) {
      REXSYS_NOISY_DEBUG("Added handle:{:08X} for {}", handle, typeid(*object).name());
    } else {
      object->Release();
    }
  }

  if (XSUCCEEDED(result)) {
    if (out_handle) {
      *out_handle = handle;
    }
  }

  return result;
}

X_STATUS ObjectTable::DuplicateHandle(X_HANDLE handle, X_HANDLE* out_handle) {
  X_STATUS result = X_STATUS_SUCCESS;
  handle = TranslateHandle(handle);

  XObject* object = LookupObject(handle, false);
  if (object) {
    result = AddHandle(object, out_handle);
    object->Release();  // Release the ref that LookupObject took
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}

X_STATUS ObjectTable::RetainHandle(X_HANDLE handle) {
  auto global_lock = global_critical_region_.Acquire();

  ObjectTableEntry* entry = LookupTable(handle);
  if (!entry) {
    return X_STATUS_INVALID_HANDLE;
  }

  entry->handle_ref_count++;
  return X_STATUS_SUCCESS;
}

X_STATUS ObjectTable::ReleaseHandle(X_HANDLE handle) {
  auto global_lock = global_critical_region_.Acquire();

  ObjectTableEntry* entry = LookupTable(handle);
  // An empty slot: the handle was closed already (its count would otherwise go below zero and the
  // close report success).
  if (!entry || !entry->object) {
    return X_STATUS_INVALID_HANDLE;
  }

  if (--entry->handle_ref_count == 0) {
    // No more references. Remove it from the table.
    return RemoveHandle(handle);
  }

  // FIXME: Return a status code telling the caller it wasn't released
  // (but not a failure code)
  return X_STATUS_SUCCESS;
}

X_STATUS ObjectTable::RemoveHandle(X_HANDLE handle) {
  X_STATUS result = X_STATUS_SUCCESS;

  handle = TranslateHandle(handle);
  if (!handle) {
    return X_STATUS_INVALID_HANDLE;
  }

  auto global_lock = global_critical_region_.Acquire();
  ObjectTableEntry* entry = LookupTable(handle);
  if (!entry) {
    return X_STATUS_INVALID_HANDLE;
  }

  if (entry->object) {
    auto object = entry->object;
    {
      std::unique_lock<std::shared_mutex> table_lock(table_mutex_);
      entry->object = nullptr;
    }
    assert_zero(entry->handle_ref_count);
    entry->handle_ref_count = 0;

    // Walk the object's handles and remove this one.
    auto handle_entry = std::find(object->handles().begin(), object->handles().end(), handle);
    if (handle_entry != object->handles().end()) {
      object->handles().erase(handle_entry);
    }

    REXSYS_NOISY_DEBUG("Removed handle:{:08X} for {}", handle, typeid(*object).name());

    // Remove object name from mapping to prevent naming collision.
    if (!object->name().empty()) {
      RemoveNameMapping(object->name());
    }
    // Release now that the object has been removed from the table.
    object->Release();
  }

  return X_STATUS_SUCCESS;
}

// The calling guest thread's call stack (the back chain at r1, each caller's return address 8
// bytes below its frame), so a log line names the code that closed a handle it no longer owned.
static std::string GuestCallers() {
  auto* thread = XThread::GetCurrentThread();
  if (!thread || !thread->thread_state() || !thread->thread_state()->context()) {
    return "-";
  }
  const auto* context = thread->thread_state()->context();
  std::string callers = fmt::format("{:08X}", static_cast<uint32_t>(context->lr));
  auto* memory = thread->memory();
  auto on_stack = [](uint32_t a) { return a >= 0x70000000u && a < 0x80000000u && !(a & 3); };
  uint32_t frame = context->r1.u32;
  for (int i = 0; i < 12 && on_stack(frame); ++i) {
    uint32_t back_chain = memory->TranslateVirtual<rex::be<uint32_t>*>(frame)->get();
    if (!on_stack(back_chain) || back_chain <= frame) break;
    uint32_t lr = memory->TranslateVirtual<rex::be<uint32_t>*>(back_chain - 8)->get();
    if (lr < 0x82000000u || lr >= 0x90000000u) break;
    callers += fmt::format(" <- {:08X}", lr);
    frame = back_chain;
  }
  return callers;
}

bool ObjectTable::IsGuestCloseRefused(const XObject* object, X_HANDLE handle, const char* what) {
  if (!object || object->type() != XObject::Type::Module) {
    return false;
  }
  REXSYS_WARN("{} of handle {:08X} refused: it names a module, which a title never holds a handle "
              "to (a stale handle value; guest stack {})",
              what, handle, GuestCallers());
  return true;
}

// A title's close of a handle value whose slot is empty: closed already. Reported (the first few),
// with the closer's stack.
static void ReportStaleGuestClose(X_HANDLE handle, const char* what) {
  static std::atomic<int> reported{0};
  if (reported.fetch_add(1) < 16) {
    REXSYS_WARN("{} of handle {:08X}, which names nothing (closed already; guest stack {})", what,
                handle, GuestCallers());
  }
}

X_STATUS ObjectTable::ReleaseGuestHandle(X_HANDLE handle) {
  auto global_lock = global_critical_region_.Acquire();
  ObjectTableEntry* entry = LookupTable(handle);
  if (entry && IsGuestCloseRefused(entry->object, handle, "Close")) {
    return X_STATUS_INVALID_HANDLE;
  }
  if (entry && !entry->object) {
    ReportStaleGuestClose(handle, "Close");
    return X_STATUS_INVALID_HANDLE;
  }
  return ReleaseHandle(handle);
}

X_STATUS ObjectTable::RemoveGuestHandle(X_HANDLE handle) {
  auto global_lock = global_critical_region_.Acquire();
  ObjectTableEntry* entry = LookupTable(handle);
  if (entry && IsGuestCloseRefused(entry->object, handle, "Close (DUPLICATE_CLOSE_SOURCE)")) {
    return X_STATUS_INVALID_HANDLE;
  }
  if (entry && !entry->object) {
    ReportStaleGuestClose(handle, "Close (DUPLICATE_CLOSE_SOURCE)");
    return X_STATUS_INVALID_HANDLE;
  }
  return RemoveHandle(handle);
}

std::vector<object_ref<XObject>> ObjectTable::GetAllObjects() {
  auto lock = global_critical_region_.Acquire();
  std::vector<object_ref<XObject>> results;

  for (uint32_t slot = 0; slot < table_capacity_; slot++) {
    auto& entry = table_[slot];
    if (entry.object && std::find(results.begin(), results.end(), entry.object) == results.end()) {
      entry.object->Retain();
      results.push_back(object_ref<XObject>(entry.object));
    }
  }

  return results;
}

void ObjectTable::PurgeAllObjects() {
  auto lock = global_critical_region_.Acquire();
  // Out of the table first, released without table_mutex_ (a destructor may come back into it).
  std::vector<XObject*> purged;
  {
    std::unique_lock<std::shared_mutex> table_lock(table_mutex_);
    for (uint32_t slot = 0; slot < table_capacity_; slot++) {
      auto& entry = table_[slot];
      if (entry.object && !entry.object->is_host_object()) {
        entry.handle_ref_count = 0;
        purged.push_back(entry.object);
        entry.object = nullptr;
      }
    }
  }
  for (XObject* object : purged) {
    object->Release();
  }
}

ObjectTable::ObjectTableEntry* ObjectTable::LookupTable(X_HANDLE handle) {
  handle = TranslateHandle(handle);
  if (!handle) {
    return nullptr;
  }

  auto global_lock = global_critical_region_.Acquire();

  // Lower 2 bits are ignored.
  uint32_t slot = GetHandleSlot(handle);
  if (slot < table_capacity_) {
    return &table_[slot];
  }

  return nullptr;
}

// Generic lookup
template <>
object_ref<XObject> ObjectTable::LookupObject<XObject>(X_HANDLE handle) {
  auto object = ObjectTable::LookupObject(handle, false);
  auto result = object_ref<XObject>(reinterpret_cast<XObject*>(object));
  return result;
}

XObject* ObjectTable::LookupObject(X_HANDLE handle, bool already_locked) {
  handle = TranslateHandle(handle);
  if (!handle) {
    return nullptr;
  }

  // Shared table_mutex_, not the global critical region: the code that changes the table holds
  // both. The table's own reference keeps the object alive until the Retain below, since it is
  // only dropped after the entry is cleared under table_mutex_. A caller that holds the global
  // critical region already excludes every change.
  XObject* object = nullptr;
  std::shared_lock<std::shared_mutex> table_lock(table_mutex_, std::defer_lock);
  if (!already_locked) {
    table_lock.lock();
  }

  // Lower 2 bits are ignored.
  uint32_t slot = GetHandleSlot(handle);

  // Verify slot.
  if (slot < table_capacity_) {
    ObjectTableEntry& entry = table_[slot];
    if (entry.object) {
      object = entry.object;
    }
  }

  // Retain the object pointer.
  if (object) {
    object->Retain();
  }

  return object;
}

void ObjectTable::GetObjectsByType(XObject::Type type, std::vector<object_ref<XObject>>* results) {
  auto global_lock = global_critical_region_.Acquire();
  for (uint32_t slot = 0; slot < table_capacity_; ++slot) {
    auto& entry = table_[slot];
    if (entry.object) {
      if (entry.object->type() == type) {
        entry.object->Retain();
        results->push_back(object_ref<XObject>(entry.object));
      }
    }
  }
}

X_HANDLE ObjectTable::TranslateHandle(X_HANDLE handle) {
  if (handle == 0xFFFFFFFF) {
    // CurrentProcess
    // assert_always();
    return 0;
  } else if (handle == 0xFFFFFFFE) {
    // CurrentThread
    return XThread::GetCurrentThreadHandle();
  } else {
    return handle;
  }
}

X_STATUS ObjectTable::AddNameMapping(const std::string_view name, X_HANDLE handle) {
  std::lock_guard<std::mutex> name_lock(name_mutex_);
  if (name_table_.count(string::string_key_case(name))) {
    return X_STATUS_OBJECT_NAME_COLLISION;
  }
  name_table_.insert({string::string_key_case::create(name), handle});
  return X_STATUS_SUCCESS;
}

void ObjectTable::RemoveNameMapping(const std::string_view name) {
  // Names are case-insensitive.
  std::lock_guard<std::mutex> name_lock(name_mutex_);
  auto it = name_table_.find(string::string_key_case(name));
  if (it != name_table_.end()) {
    name_table_.erase(it);
  }
}

X_STATUS ObjectTable::GetObjectByName(const std::string_view name, X_HANDLE* out_handle) {
  // Names are case-insensitive.
  // Look up handle under name lock only -- do NOT hold name_mutex_ while
  // acquiring global lock (RemoveHandle takes global -> name ordering).
  X_HANDLE handle;
  {
    std::lock_guard<std::mutex> name_lock(name_mutex_);
    auto it = name_table_.find(string::string_key_case(name));
    if (it == name_table_.end()) {
      *out_handle = X_INVALID_HANDLE_VALUE;
      return X_STATUS_OBJECT_NAME_NOT_FOUND;
    }
    handle = it->second;
  }
  *out_handle = handle;

  // Retain under global lock via normal LookupObject path.
  // The handle may have been removed between releasing name_mutex_ and
  // acquiring global lock -- LookupObject returns nullptr in that case.
  auto obj = LookupObject(handle, false);
  if (obj) {
    obj->RetainHandle();
    obj->Release();
  }

  return X_STATUS_SUCCESS;
}

bool ObjectTable::Save(stream::ByteStream* stream) {
  stream->Write<uint32_t>(table_capacity_);
  for (uint32_t i = 0; i < table_capacity_; i++) {
    auto& entry = table_[i];
    stream->Write<int32_t>(entry.handle_ref_count);
  }

  return true;
}

bool ObjectTable::Restore(stream::ByteStream* stream) {
  auto global_lock = global_critical_region_.Acquire();
  std::unique_lock<std::shared_mutex> table_lock(table_mutex_);
  Resize(stream->Read<uint32_t>());
  for (uint32_t i = 0; i < table_capacity_; i++) {
    auto& entry = table_[i];
    // entry.object = nullptr;
    entry.handle_ref_count = stream->Read<int32_t>();
  }

  return true;
}

X_STATUS ObjectTable::RestoreHandle(X_HANDLE handle, XObject* object) {
  uint32_t slot = GetHandleSlot(handle);
  auto global_lock = global_critical_region_.Acquire();
  assert_true(table_capacity_ > slot);

  if (table_capacity_ > slot) {
    object->Retain();
    std::unique_lock<std::shared_mutex> table_lock(table_mutex_);
    auto& entry = table_[slot];
    entry.object = object;
  }

  return X_STATUS_SUCCESS;
}

}  // namespace rex::system::util
