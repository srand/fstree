#include "cache.hpp"

#include "directory_iterator.hpp"
#include "event.hpp"
#include "exception.hpp"
#include "filesystem.hpp"
#include "hash.hpp"
#include "inode.hpp"
#include "thread_pool.hpp"
#include "wait_group.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <unordered_set>

namespace fs = std::filesystem;

namespace fstree {

namespace {

// Queues a job that reports to the wait group when it is done. If the job
// can't be queued it is not counted, so that it is not waited for forever.
template <typename F>
void enqueue_job(fstree::pool& jobs, wait_group& wg, F&& job) {
  wg.add(1);
  try {
    jobs.enqueue(std::forward<F>(job));
  }
  catch (...) {
    wg.done();
    throw;
  }
}

}  // namespace

std::filesystem::path cache::default_path() { return fstree::cache_path(); }

cache::cache()
    : _objectdir(default_path() / "objects"),
      _tmpdir(default_path() / "tmp"),
      _max_size(default_max_size),
      _max_size_slice(default_max_size >> 8),
      _retention_period(default_retention),
      _lock(default_path() / "objects" / "lock") {
  std::error_code ec;

  std::filesystem::create_directories(_objectdir, ec);
  if (ec) {
    throw std::runtime_error("failed to create cache object directory: " + _objectdir.string() + ": " + ec.message());
  }

  std::filesystem::create_directories(_tmpdir, ec);
  if (ec) {
    throw std::runtime_error("failed to create cache temporary directory: " + _tmpdir.string() + ": " + ec.message());
  }
}

cache::cache(const std::filesystem::path& path, size_t max_size, std::chrono::seconds retention_period)
    : _objectdir(path / "objects"),
      _tmpdir(path / "tmp"),
      _max_size(max_size),
      _max_size_slice(max_size >> 8),
      _retention_period(retention_period),
      _lock(path / "objects" / "lock") {
  std::error_code ec;

  std::filesystem::create_directories(_objectdir, ec);
  if (ec) {
    throw std::runtime_error("failed to create cache object directory: " + _objectdir.string() + ": " + ec.message());
  }

  std::filesystem::create_directories(_tmpdir, ec);
  if (ec) {
    throw std::runtime_error("failed to create cache temporary directory: " + _tmpdir.string() + ": " + ec.message());
  }
}

void cache::add(fstree::index& index, bool dirty_only) {
  event("cache::add", index.root_path());

  pool& pool = get_pool();
  wait_group wg;

  // Sort the index into changed files, which must be hashed, and unchanged
  // files and directories, whose objects need only be found in the cache.
  std::vector<inode::ptr> dirty_files, clean_files, dirs;
  for (const auto& inode : index) {
    if (inode->is_file()) {
      if (inode->is_dirty()) {
        dirty_files.push_back(inode);
      }
      else if (!dirty_only) {
        clean_files.push_back(inode);
      }
    }
    else if (inode->is_directory() && (!dirty_only || inode->is_dirty())) {
      dirs.push_back(inode);
    }
  }

  // Whether the tree object of each directory must be created
  std::vector<char> dirs_missing(dirs.size(), 0);

  // Jobs refer to this frame, so they must finish before an exception leaves it
  wait_guard guard(wg);

  // Runs a function in the pool, reporting exceptions to the wait group
  const auto run = [&pool, &wg](std::function<void()> f) {
    enqueue_job(pool, wg, [&wg, f = std::move(f)]() {
      try {
        f();
        wg.done();
      }
      catch (const std::exception& e) {
        wg.exception(e);
      }
    });
  };

  // Hash each changed file in a task of its own, as files can be large.
  for (const auto& inode : dirty_files) {
    run([this, &index, inode]() {
      inode->rehash(index.root_path());
      if (!has_object(inode->hash())) {
        event("cache::add", inode->path(), "dirty");
        create_file(index.root_path(), inode);
      }
    });
  }

  // Finding an object takes a single system call, which costs less than
  // scheduling a task for it, so unchanged entries are checked in batches.
  constexpr size_t batch_size = 64;

  for (size_t begin = 0; begin < clean_files.size(); begin += batch_size) {
    size_t end = (std::min)(begin + batch_size, clean_files.size());
    run([this, &index, &clean_files, begin, end]() {
      for (size_t i = begin; i < end; i++) {
        const auto& inode = clean_files[i];
        if (!has_object(inode->hash())) {
          event("cache::add", inode->path(), "missing");
          create_file(index.root_path(), inode);
        }
      }
    });
  }

  for (size_t begin = 0; begin < dirs.size(); begin += batch_size) {
    size_t end = (std::min)(begin + batch_size, dirs.size());
    run([this, &dirs, &dirs_missing, begin, end]() {
      for (size_t i = begin; i < end; i++) {
        dirs_missing[i] = dirs[i]->is_dirty() || !has_tree(dirs[i]->hash());
      }
    });
  }

  wg.wait_rethrow();

  // List of dirty directory inodes, in index order
  std::vector<inode::ptr> dirty_dirs;
  for (size_t i = 0; i < dirs.size(); i++) {
    if (dirs_missing[i]) {
      dirty_dirs.push_back(dirs[i]);
    }
  }

  // Create directory nodes in reverse order
  for (auto it = dirty_dirs.rbegin(); it != dirty_dirs.rend(); ++it) {
    if ((*it)->is_dirty()) {
      event("cache::add", (*it)->path(), "dirty");
    }
    else {
      event("cache::add", (*it)->path(), "missing");
    }

    create_dirtree(*it);
  }

  create_dirtree(index.root());
}

void cache::read_tree(const fstree::digest& hash, inode::ptr& inode) {
  std::error_code ec;

#ifdef _WIN32
  auto lock = _lock.lock();
#endif

  inode->set_hash(hash);

  std::filesystem::path object = tree_path(inode);
  if (!std::filesystem::exists(object, ec)) {
    throw std::runtime_error("tree object not found in local cache: " + hash.string());
  }

  std::ifstream file(object, std::ios::binary);
  if (!file) {
    throw std::runtime_error("failed to open tree object: " + object.string() + ": " + ec.message());
  }

  file >> *inode;
}

void cache::index_from_tree(const fstree::digest& hash, fstree::index& index) {
  std::vector<inode::ptr> trees;
  pool& pool = get_pool();
  std::mutex mutex;
  wait_group wg;

  // Add root directory
  index.root()->set_hash(hash);
  index.root()->set_status(fstree::file_status(fs::file_type::directory, fs::perms::none));
  trees.push_back(index.root());

  // Recursively read tree objects in parallel
  while (!trees.empty()) {
    std::vector<inode::ptr> new_trees;

    // Jobs refer to this frame, so they must finish before an exception leaves it
    wait_guard guard(wg);

    // For each tree, read its content and add child directories to the list of trees to read.
    for (auto& tree : trees) {
      enqueue_job(pool, wg, [this, &index, &mutex, &wg, &tree, &new_trees]() {
        try {
          read_tree(tree->hash(), tree);

          for (auto& inode : *tree) {
            std::lock_guard<std::mutex> lock(mutex);
            index.push_back(inode);

            if (inode->is_directory()) {
              new_trees.push_back(inode);
            }
          }

          wg.done();
        }
        catch (const std::exception& e) {
          wg.exception(e);
        }
      });
    }

    // Wait for all jobs to finish.
    wg.wait_rethrow();

    trees = std::move(new_trees);
  }
}

void cache::create_file(const std::filesystem::path& root, const inode::ptr& inode) {
  std::error_code ec;

  std::filesystem::path object_path = file_path(inode);
  std::filesystem::path tmp = _tmpdir;
  FILE* fp = fstree::mkstemp(tmp);
  if (!fp) {
    throw std::runtime_error("failed to create temporary file: " + tmp.string() + ": " + std::strerror(errno));
  }
  fclose(fp);

  std::filesystem::copy_file(root / to_path(inode->path()), tmp, std::filesystem::copy_options::overwrite_existing, ec);
  if (ec) {
    std::error_code remove_ec;
    std::filesystem::remove(tmp, remove_ec);
    throw std::runtime_error("failed to copy file: " + inode->path() + ": " + ec.message());
  }

  std::filesystem::permissions(tmp, std::filesystem::perms(0600), ec);
  if (ec) {
    std::error_code remove_ec;
    std::filesystem::remove(tmp, remove_ec);
    throw std::runtime_error("failed to set file permissions: " + inode->path() + ": " + ec.message());
  }

  if (!std::filesystem::create_directories(object_path.parent_path(), ec)) {
    // If the directory already exists, it's fine.
    if (ec) {
      std::error_code remove_ec;
      std::filesystem::remove(tmp, remove_ec);
      throw std::runtime_error(
          "failed to create directory: " + object_path.parent_path().string() + ": " + ec.message());
    }
  }

  try {
    lock_file shard_lock(object_path.parent_path() / ".lock");
    auto lock = shard_lock.lock();

    if (!has_object(inode->hash())) {
      fstree::link_file(tmp, object_path);
    }
  }
  catch (...) {
    std::error_code remove_ec;
    std::filesystem::remove(tmp, remove_ec);
    throw;
  }

  std::filesystem::remove(tmp, ec);
}

void cache::create_dirtree(inode::ptr& node) {
  std::error_code ec;

  node->sort();

  // Create ostream from file pointer
  std::ostringstream file(std::ios::binary);
  if (!file) {
    throw std::runtime_error(std::string("failed to create temporary file: ") + std::strerror(errno));
  }

  file << *node;
  file.flush();

  // Create temporary file using mkstemp, without knowing its hash yet, and write direntries.
  std::filesystem::path tmp = _tmpdir;
  FILE* fp = fstree::mkstemp(tmp);
  if (!fp) {
    throw std::runtime_error("failed to create temporary file: " + tmp.string() + ": " + std::strerror(errno));
  }
  if (fwrite(file.str().data(), 1, file.str().size(), fp) != file.str().size()) {
    int err = errno;
    fclose(fp);
    std::filesystem::remove(tmp, ec);
    throw std::runtime_error("failed to write to temporary file: " + tmp.string() + ": " + std::strerror(err));
  }

  // Closing flushes what fwrite buffered, which for a tree object is usually
  // all of it. The file is hashed below, so a failure here would otherwise
  // store the truncated tree under its own digest.
  if (fclose(fp) != 0) {
    int err = errno;
    std::filesystem::remove(tmp, ec);
    throw std::runtime_error("failed to write to temporary file: " + tmp.string() + ": " + std::strerror(err));
  }

  // Then calculate the hash of the file and move it to the object directory.
  fstree::digest hash = hashsum_hex_file(tmp);
  node->set_hash(hash);

  std::filesystem::path object_path = tree_path(node);
  if (std::filesystem::exists(object_path, ec)) {
    std::filesystem::remove(tmp, ec);
    return;
  }

  if (!std::filesystem::create_directories(object_path.parent_path(), ec)) {
    // If the directory already exists, it's fine.
    if (ec) {
      std::filesystem::remove(tmp, ec);
      throw std::runtime_error(
          "failed to create directory: " + object_path.parent_path().string() + ": " + ec.message());
    }
  }

  lock_file shard_lock(object_path.parent_path() / ".lock");
  auto lock = shard_lock.lock();

  if (std::filesystem::exists(object_path, ec)) {
    std::filesystem::remove(tmp, ec);
    return;
  }

  std::filesystem::rename(tmp, object_path, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    throw std::runtime_error("failed to rename temporary file: " + tmp.string() + ": " + ec.message());
  }
}

std::filesystem::path cache::file_path(const fstree::digest& hash) {
  auto hex = hash.hexdigest();
  return _objectdir / hex.substr(0, 2) / (hex.substr(2) + ".file");
}

std::filesystem::path cache::file_path(const inode::ptr& inode) { return file_path(inode->hash()); }

std::filesystem::path cache::tree_path(const fstree::digest& hash) {
  auto hex = hash.hexdigest();
  return _objectdir / hex.substr(0, 2) / (hex.substr(2) + ".tree");
}

std::filesystem::path cache::tree_path(const inode::ptr& inode) { return tree_path(inode->hash()); }

void cache::pull_object(fstree::remote& remote, const fstree::digest& hash) {
#ifdef _WIN32
  auto lock = _lock.lock();
#endif
  if (!has_object(hash)) {
    event("cache::pull_object", hash.string());
    std::filesystem::path object_path = file_path(hash);
    remote.read_object(hash, object_path, _tmpdir);
  }
}

void cache::pull_tree(fstree::remote& remote, const fstree::digest& hash) {
#ifdef _WIN32
  auto lock = _lock.lock();
#endif
  if (!has_tree(hash)) {
    event("cache::pull_tree", hash.string());
    std::filesystem::path object_path = tree_path(hash);
    remote.read_object(hash, object_path, _tmpdir);
  }
}

bool cache::has_object(const fstree::digest& hash) {
  std::filesystem::path object = file_path(hash);
  // Check if the object exists and is a regular file
  // by opening it for reading. This modifies the
  // access time so that the eviction algorithm can
  // take it into account.

  return fstree::touch(object);
}

bool cache::has_tree(const fstree::digest& hash) {
  std::filesystem::path object = tree_path(hash);
  // Check if the object exists and is a regular file
  // by opening it for reading. This modifies the
  // access time so that the eviction algorithm can
  // take it into account.

  return fstree::touch(object);
}

void cache::copy_file(const fstree::digest& hash, const std::filesystem::path& to) {
  std::filesystem::copy_file(file_path(hash), to, std::filesystem::copy_options::overwrite_existing);
}

void cache::cat_object(const fstree::digest& hash, std::ostream& os) {
  std::ifstream object(file_path(hash), std::ios::binary);
  if (!object) {
    throw std::runtime_error("object not found in local cache: " + hash.string());
  }

  // An empty file inserts no characters, which sets failbit without an error
  if (object.peek() != std::ifstream::traits_type::eof()) {
    os << object.rdbuf();
  }
  os.flush();
  if (!os || object.bad()) {
    throw std::runtime_error("failed writing object: " + hash.string() + ": " + std::strerror(errno));
  }
}

void cache::push_object(fstree::remote& remote, const fstree::digest& hash) {
  event("cache::push_object", hash.string());
  std::filesystem::path object_path = file_path(hash);
  remote.write_object(hash, object_path);
}

void cache::push_tree(fstree::remote& remote, const fstree::digest& hash) {
  event("cache::push_tree", hash.string());
  std::filesystem::path object_path = tree_path(hash);
  remote.write_object(hash, object_path);
}

void cache::push_without_tree_lookup(
    const fstree::index& index,
    fstree::remote& remote,
    const fstree::remote::missing_callback& upload_missing) {
  pool& pool = get_pool();
  wait_group wg;
  std::mutex mutex;
  std::vector<fstree::digest> missing_trees, missing_objects;

  // Identical files and directories share a digest, check each only once
  std::unordered_set<std::string> checked;

  // Jobs refer to this frame, so they must finish before an exception leaves it
  wait_guard guard(wg);

  const auto check = [&](const fstree::digest& hash, bool is_tree) {
    if (!checked.insert(hash.string()).second) return;

    // Each check is a request to the remote, so run them in parallel
    enqueue_job(pool, wg, [&, hash, is_tree]() {
      try {
        if (!remote.has_object(hash)) {
          std::lock_guard<std::mutex> lock(mutex);
          (is_tree ? missing_trees : missing_objects).push_back(hash);
        }
        wg.done();
      }
      catch (const std::exception& e) {
        wg.exception(e);
      }
    });
  };

  check(index.root()->hash(), true);
  for (const auto& inode : index) {
    if (inode->is_directory()) {
      check(inode->hash(), true);
    }
    else if (inode->is_file()) {
      check(inode->hash(), false);
    }
  }

  wg.wait_rethrow();

  upload_missing(missing_trees, missing_objects);
}

void cache::push(const fstree::index& index, fstree::remote& remote) {
  event("cache::push", index.root()->hash().string(), index.size());

  pool& pool = get_pool();
  wait_group wg;

  // List of trees to check for presence in the remote
  std::vector<fstree::digest> check_trees;

  // Trees uploaded in the current round, to be checked in the next
  std::vector<fstree::digest> next_trees;

  // Mutex to protect next_trees and pushed
  std::mutex mutex;

  // Digests that have been scheduled for upload. Identical files and
  // directories share a digest and the remote may report each occurrence
  // as missing, but each only needs to be uploaded once.
  std::unordered_set<std::string> pushed;
  const auto first_push = [&](const fstree::digest& hash) {
    std::lock_guard<std::mutex> lock(mutex);
    return pushed.insert(hash.string()).second;
  };

  // Uploads refer to this frame, so they must finish before an exception
  // leaves it
  wait_guard guard(wg);

  // Upload missing trees and objects in parallel
  const auto upload_missing = [&](const std::vector<fstree::digest>& missing_trees,
                                  const std::vector<fstree::digest>& missing_objects) {
    for (const auto& hash : missing_objects) {
      if (!first_push(hash)) continue;
      event("cache::remote_missing_object", hash.string());

      enqueue_job(pool, wg, [this, &wg, &remote, hash]() {
        try {
          push_object(remote, hash);
          wg.done();
        }
        catch (const std::exception& e) {
          wg.exception(e);
        }
      });
    }

    for (const auto& hash : missing_trees) {
      if (!first_push(hash)) continue;
      event("cache::remote_missing_tree", hash.string());

      enqueue_job(pool, wg, [this, &next_trees, &mutex, &wg, &remote, hash]() {
        try {
          push_tree(remote, hash);

          // Check the tree's children in the next round now that it's been pushed
          {
            std::lock_guard<std::mutex> lock(mutex);
            next_trees.push_back(hash);
          }

          // Nothing of the frame may be used once done, as the push may then
          // return. That includes the mutex, which must be unlocked before.
          wg.done();
        }
        catch (const std::exception& e) {
          wg.exception(e);
        }
      });
    }
  };

  // First add the root tree to be checked
  check_trees.push_back(index.root()->hash());

  // Look up all trees of a round in a single request. Missing trees are looked
  // up again in the next round, once uploaded, to find which of their children
  // are missing. The number of rounds thus follows the depth of the tree.
  while (!check_trees.empty()) {
    // Query the remote for missing trees and objects, uploading them as
    // they are reported.
    try {
      remote.has_tree(check_trees, upload_missing);
    }
    catch (const fstree::unsupported_operation& e) {
      // The remote cannot look up trees, so check every tree and object in the
      // index individually instead. That covers the whole tree in one pass, so
      // there are no further rounds once the missing ones are uploaded.
      push_without_tree_lookup(index, remote, upload_missing);
      wg.wait_rethrow();
      return;
    }

    wg.wait_rethrow();

    check_trees = std::move(next_trees);
    next_trees.clear();
  }
}

void cache::pull(fstree::index& index, fstree::remote& remote, const fstree::digest& tree_hash) {
  event("cache::pull", tree_hash.string(), index.size());

  pool& pool = get_pool();
  wait_group wg;

  // List of missing objects
  std::vector<inode::ptr> trees;

  // Add root directory
  index.root()->set_hash(tree_hash);
  index.root()->set_status(fstree::file_status(fs::file_type::directory, fs::perms::none));
  trees.push_back(index.root());

  // Check if trees are present locally, otherwise pull the tree from the remote.
  // Pull all objects in parallel.
  while (!trees.empty()) {
    // Jobs refer to this frame, so they must finish before an exception leaves it
    wait_guard guard(wg);

    // Pull all discovered trees in parallel
    for (auto& tree : trees) {
      enqueue_job(pool, wg, [this, &wg, &remote, &tree]() {
        try {
          pull_tree(remote, tree->hash());
          read_tree(tree->hash(), tree);
          wg.done();
        }
        catch (const std::exception& e) {
          wg.exception(e);
        }
      });
    }

    // Wait for all jobs to finish
    wg.wait_rethrow();

    // Pull all objects in parallel, add trees to list of trees to pull
    std::mutex mutex;
    std::vector<inode::ptr> new_trees;
    wait_guard objects_guard(wg);
    for (auto& tree : trees) {
      enqueue_job(pool, wg, [this, &index, &wg, &remote, tree, &new_trees, &pool, &mutex]() {
        try {
          for (auto& inode : *tree) {
            {
              std::lock_guard<std::mutex> lock(mutex);
              index.push_back(inode);
            }

            if (inode->is_symlink()) continue;

            if (inode->is_directory()) {
              std::lock_guard<std::mutex> lock(mutex);
              new_trees.push_back(inode);
              continue;
            }

            enqueue_job(pool, wg, [this, &wg, &remote, inode]() {
              try {
                pull_object(remote, inode->hash());
                wg.done();
              }
              catch (const std::exception& e) {
                wg.exception(e);
              }
            });
          }

          wg.done();
        }
        catch (const std::exception& e) {
          // Reported to the pull, rather than ending the process
          wg.exception(e);
        }
      });
    }

    // Wait for all jobs to finish
    wg.wait_rethrow();

    trees = std::move(new_trees);
  }
}

bool cache::claim_eviction(std::chrono::seconds interval) {
  // The time eviction was last claimed is the modification time of a file
  std::filesystem::path stamp = _objectdir.parent_path() / "evict.stamp";
  auto now = std::filesystem::file_time_type::clock::now();

  std::error_code ec;
  auto last = std::filesystem::last_write_time(stamp, ec);
  if (ec) {
    // Never claimed
    std::ofstream create(stamp, std::ios::app);
  }
  else if (last <= now && now - last < interval) {
    // Claimed recently. A time in the future, after the clock was set back,
    // counts as long ago so that it cannot keep eviction from running.
    return false;
  }

  std::filesystem::last_write_time(stamp, now, ec);
  return true;
}

void cache::evict() {
  fstree::wait_group wg;

  // Jobs refer to this frame, so they must finish before an exception leaves it
  wait_guard guard(wg);

  for (const auto& entry : sorted_directory_iterator(_objectdir, glob_list(), false)) {
    if (entry->is_directory()) {
      enqueue_job(get_pool(), wg, [this, entry, &wg]() {
        try {
          evict_subdir(_objectdir / to_path(entry->path()));
          wg.done();
        }
        catch (const std::exception& e) {
          wg.exception(e);
        }
      });
    }
  }

  wg.wait_rethrow();
}

void cache::evict_subdir(const std::filesystem::path& dir) {
  lock_file shard_lock(dir / ".lock");
  auto lock = shard_lock.try_lock();
  if (!lock) {
    event("cache::evict", dir.string(), "locked");
    return;
  }

  const auto sort_by_mtime = [](const inode::ptr& a, const inode::ptr& b) {
    return a->last_write_time() < b->last_write_time();
  };
  sorted_directory_iterator objects(dir, glob_list(), sort_by_mtime, false);

  // Summarize the size of all objects in the directory
  size_t size = 0;
  for (const auto& inode : objects) {
    if (inode->name() == ".lock") {
      continue;
    }
    size += inode->size();
  }

  // Evict objects until the size is below the cache limit
  for (const auto& inode : objects) {
    if (inode->name() == ".lock") {
      continue;
    }

    if (size < _max_size_slice) {
      break;
    }

    // First check if the object is still present and if it is, check the access time
    // with the shard lock held.
    fstree::stat status;

    try {
      fstree::lstat(dir / to_path(inode->path()), status);
    }
    catch (const std::exception& e) {
      // The object has likely been removed by another thread, continue with the next object.
      continue;
    }

    // Skip objects that have been accessed recently.
    auto mtime = std::chrono::nanoseconds(status.last_write_time);
    auto curtime = std::chrono::system_clock::now().time_since_epoch();
    if (mtime + _retention_period > curtime) {
      continue;
    }

    std::error_code ec;
    std::filesystem::remove(dir / to_path(inode->path()), ec);
    if (ec) {
      throw std::runtime_error("failed to remove cache object: " + inode->hash().string() + ": " + ec.message());
    }

    size -= inode->size();

    event("cache::evict", to_utf8(dir / to_path(inode->path())));
  }
}

}  // namespace fstree
