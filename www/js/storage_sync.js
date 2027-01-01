(() => {

    const i18n = AirCANnect.i18n;
    let storagePath = "/";
    let storageSort = "name";
    let storageOffset = 0;
    let storageLimit = 64;
    let storageNextOffset = null;
    let storageListController = null;
    let storageRefreshOnOpen = false;
    let storageBrowserPaused = false;
    let storageOperationData = null;
    let storageUsbState = "local";
    let storageUsbRequestPending = false;
    let storageArchiveJobId = 0;
    let storageArchiveDownloadStartedId = 0;
    let storageDeleteJobId = 0;
    let storageEntries = [];
    let storageSelectedNames = new Set();
    let storageArchiveBusy = false;
    let storageDeleteBusy = false;
    let storageRenameBusy = false;
    let storageUploadBusy = false;
    let storageUploadOperation = null;

    function exportCard(id, name, prefix) {
      const account = id !== "smb" && id !== "nfs";
      const status = id === "smb" ? "edfSync" : prefix;
      const template = document.getElementById("edfExportCard");
      const card = template.content.firstElementChild.cloneNode(true);
      i18n.translate(card);
      card.querySelectorAll("[data-status]").forEach(node => node.id = status + node.dataset.status);
      card.querySelectorAll("[data-control]").forEach(node => node.id = prefix + node.dataset.control);
      card.querySelectorAll("[data-action]").forEach(node => node.dataset.value = id);
      card.querySelector(".card-toggle").setAttribute("aria-controls", prefix + "Details");

      const start = card.querySelector('[data-action="sync.start"]');
      const check = card.querySelector('[data-action="sync.check"]');
      const body = card.querySelector(".export-body");
      const resultRow = card.querySelector('[data-status="Result"]').parentElement;
      const endpointRow = card.querySelector('[data-status="Endpoint"]').parentElement;

      start.id = id === "smb" ? "edfSyncBtn" : prefix + "SyncBtn";
      i18n.text(card.querySelector(".label"), i18n.message("ui.export.sync", {name}));
      template.before(card);

      return {id, name, account, status, start, check, msg: prefix + "Msg",
        body, resultRow, endpointRow,
        busy: false, configured: false, checking: false, settledMs: null, lastStatus: null};
    }

    const destinations = {
      smb: exportCard("smb", "SMB", "edfSmb"),
      nfs: exportCard("nfs", "NFS", "edfNfs"),
      sleephq: exportCard("sleephq", "SleepHQ", "edfSleepHq"),
      aerivue: exportCard("aerivue", "Aerivue", "edfAerivue"),
      breathingroom: exportCard("breathingroom", "Breathing Room", "edfBreathingRoom"),
    };

    const storageErrorText = AirCANnect.http.responseError;

    async function fetchStorageList(path, offset, limit, refresh, signal) {
      const url = "/api/storage/list?path=" + encodeURIComponent(path) +
        "&sort=" + storageSort +
        "&offset=" + encodeURIComponent(offset || 0) +
        "&limit=" + encodeURIComponent(limit || 128) +
        (refresh ? "&refresh=1" : "");

      const response = await AirCANnect.http.request(url, {cache: "no-store", signal});
      if (!response.ok) throw new Error(storageErrorText(await response.text(), response.status));
      return response.json();
    }

    function storageParentPath(path) {
      if (!path || path === "/") return "/";
      const index = path.lastIndexOf("/");
      return index <= 0 ? "/" : path.slice(0, index);
    }

    function storageSetBadge(text, cls) {
      const badge = document.getElementById("storageBadge");
      if (!badge) return;
      i18n.text(badge, text);
      badge.className = "badge" + (cls ? " " + cls : "");
    }

    function edfSessionLabel(prefix) {
      const match = String(prefix || "").match(/^(\d{4})(\d{2})(\d{2})_(\d{2})(\d{2})(\d{2})$/);
      if (!match) return prefix || "--";
      return match[1] + "-" + match[2] + "-" + match[3] + " " +
        match[4] + ":" + match[5] + ":" + match[6];
    }

    function renderEdfOverview(status) {
      const edf = status && status.edf;
      const error = String(edf && edf.error || "").trim();
      if (!edf || !edf.ready) {
        AirCANnect.ui.text("edfLastSession", error ? i18n.message("status.unavailable") :
          (!edf || edf.refreshing ? i18n.message("ui.loading") : i18n.message("status.unavailable")));
        AirCANnect.ui.text("edfLastFiles", error || "--");
        return;
      }

      const session = String(edf.session || "");
      AirCANnect.ui.text("edfLastSession", session ?
        edfSessionLabel(session) : i18n.message("storage.no_sessions"));
      if (!session) {
        AirCANnect.ui.text("edfLastFiles", error || "--");
        return;
      }

      const fileCount = Number(edf.file_count) || 0;
      const recorded = i18n.join([
        i18n.message("storage.file_count", {count: fileCount}), ", ",
        AirCANnect.i18n.bytes(Number(edf.bytes) || 0),
        error ? "; " + error : "",
      ]);
      AirCANnect.ui.text("edfLastFiles", recorded);
    }

    function storageSelectionUi() {
      const selected = storageSelectedNames.size;
      const browserBlocked = storageBrowserPaused || storageUsbState !== "local";
      const storageJobBusy = storageArchiveBusy || storageDeleteBusy ||
        storageRenameBusy || storageUploadBusy || storageUsbState !== "local";
      const exportBusy = Object.values(destinations).some(target => target.busy);
      const archiveBusy = storageJobBusy || exportBusy;
      const destructiveBusy = storageJobBusy || exportBusy;
      const endpointBusy = storageJobBusy || exportBusy;
      const selectAll = document.getElementById("storageSelectAll");
      if (selectAll) {
        const selectable = storageEntries.length;
        selectAll.disabled = storageJobBusy || selectable === 0;
        selectAll.checked = selectable > 0 && selected === selectable;
        selectAll.indeterminate = selected > 0 && selected < selectable;
      }
      document.querySelectorAll("[data-storage-select]").forEach((input) => {
        input.disabled = storageJobBusy;
        input.checked = storageSelectedNames.has(input.dataset.storageSelect || "");
      });
      const archiveBtn = document.getElementById("storageArchiveBtn");
      if (archiveBtn) {
        archiveBtn.disabled = archiveBusy || selected === 0;
        i18n.text(archiveBtn, selected > 0 ?
          i18n.message("storage.download_selected", {count: selected}) :
          i18n.message("ui.download.selected"));
      }
      const deleteBtn = document.getElementById("storageDeleteBtn");
      if (deleteBtn) {
        deleteBtn.disabled = destructiveBusy || selected === 0;
        i18n.text(deleteBtn, selected > 0 ?
          i18n.message("storage.delete_selected", {count: selected}) :
          i18n.message("ui.delete.selected"));
      }
      const uploadBtn = document.getElementById("storageUploadBtn");
      if (uploadBtn) uploadBtn.disabled = storageBrowserPaused || storageJobBusy || exportBusy;
      for (const [id, unavailable] of [
        ["storageUpBtn", storagePath === "/"],
        ["storagePrevBtn", storageOffset <= 0],
        ["storageNextBtn", storageNextOffset === null],
        ["storageRefreshBtn", false],
      ]) {
        const button = document.getElementById(id);
        if (button) button.disabled = browserBlocked || unavailable;
      }
      for (const target of Object.values(destinations)) {
        const blocked = endpointBusy || !target.configured;
        target.start.disabled = blocked || target.waitForCheck;
        target.check.disabled = storageJobBusy || !target.configured || target.checkDeferred;
      }
      document.querySelectorAll("[data-storage-action]").forEach((button) => {
        button.disabled = storageJobBusy ||
          ((button.dataset.storageAction === "archive" ||
            button.dataset.storageAction === "rename") && exportBusy);
      });
    }

    function storageClearSelection() {
      storageSelectedNames.clear();
      storageSelectionUi();
    }

    function clearStorageListing() {
      storageOffset = 0;
      storageNextOffset = null;
      storageEntries = [];
      document.getElementById("storageList").replaceChildren();
      storageClearSelection();
    }

    function storageToggleSelected(name, checked) {
      if (!name) return;
      if (checked) {
        storageSelectedNames.add(name);
      } else {
        storageSelectedNames.delete(name);
      }
      storageSelectionUi();
    }

    function storageToggleSelectAll(checked) {
      storageSelectedNames.clear();
      if (checked) {
        storageEntries.forEach((entry) => {
          if (entry && entry.name) storageSelectedNames.add(entry.name);
        });
      }
      storageSelectionUi();
    }

    function openStoragePath(path) {
      const directory = "/" + path.split("/").filter(Boolean).join("/");
      const query = directory === "/" ? "" :
        new URLSearchParams({path: directory}).toString().replaceAll("%2F", "/");
      AirCANnect.pages.show("storage", query);
    }

    function storageOpenEntry(entry) {
      if (!entry) return;
      if (entry.type === "dir") {
        openStoragePath(entry.path);
      } else if (entry.path) {
        storageDownload(entry.path);
      }
    }

    function storageDownloadEntry(entry) {
      if (!entry || !entry.path) return;
      if (entry.type === "dir") {
        storageArchivePath(entry.path);
      } else {
        storageDownload(entry.path);
      }
    }

    function renderStorageList(data) {
      storagePath = data && data.path ? data.path : storagePath;
      storageLimit = Number(data && data.limit) || storageLimit;
      storageNextOffset =
        data && data.next_offset !== null && data.next_offset !== undefined &&
        Number.isFinite(Number(data.next_offset)) ?
          Number(data.next_offset) : null;
      const entries = data && Array.isArray(data.entries) ? data.entries : [];
      storageEntries = entries;
      const visibleNames = new Set(entries.map((entry) => entry.name));
      storageSelectedNames.forEach((name) => {
        if (!visibleNames.has(name)) storageSelectedNames.delete(name);
      });

      storageSetBadge(i18n.message(data && data.truncated ?
        "storage.page_items" : "storage.items", {count: entries.length}),
        data && data.truncated ? "warn" : "good");

      const root = document.getElementById("storageList");
      if (!root) return;
      root.innerHTML = "";
      if (!entries.length) {
        const empty = document.createElement("div");
        empty.className = "storage-empty";
        i18n.text(empty, i18n.message("storage.no_files"));
        root.appendChild(empty);
        storageSelectionUi();
        return;
      }
      entries.forEach((entry) => {
        const row = document.createElement("div");
        row.className = "storage-entry";
        const select = document.createElement("label");
        select.className = "storage-select";
        const checkbox = document.createElement("input");
        checkbox.type = "checkbox";
        checkbox.dataset.storageSelect = entry.name || "";
        checkbox.checked = storageSelectedNames.has(entry.name || "");
        checkbox.onchange = () => storageToggleSelected(entry.name, checkbox.checked);
        select.appendChild(checkbox);
        const info = document.createElement("div");
        const name = document.createElement("div");
        name.className = "storage-name";
        i18n.text(name, entry.name || entry.path || "--");
        name.tabIndex = 0;
        name.onclick = () => storageOpenEntry(entry);
        name.onkeydown = (event) => {
          if (event.key === "Enter" || event.key === " ") {
            event.preventDefault();
            storageOpenEntry(entry);
          }
        };
        const meta = document.createElement("div");
        meta.className = "storage-meta";
        const metaParts = [entry.type === "dir" ?
          (entry.path || "") : AirCANnect.i18n.bytes(entry.size)];
        const modified = AirCANnect.format.modified(entry.modified);
        if (modified) metaParts.push(modified);
        i18n.text(meta, i18n.join(metaParts.filter(Boolean), " | "));
        info.appendChild(name);
        info.appendChild(meta);

        const actions = document.createElement("div");
        actions.className = "storage-entry-actions";
        const rename = document.createElement("button");
        rename.className = "btn";
        i18n.text(rename, i18n.message("storage.rename"));
        rename.dataset.storageAction = "rename";
        rename.onclick = () => storageRenameEntry(entry);
        const download = document.createElement("button");
        download.className = "btn primary storage-action";
        i18n.text(download, "\u2193");
        const downloadLabel = entry.type === "dir" ?
          i18n.message("storage.download_directory") :
          i18n.message("storage.download_file");
        i18n.text(download, downloadLabel, "title");
        i18n.text(download, downloadLabel, "aria-label");
        download.dataset.storageAction = entry.type === "dir" ? "archive" : "download";
        download.onclick = () => storageDownloadEntry(entry);
        actions.appendChild(rename);
        actions.appendChild(download);
        if (entry.type !== "dir" &&
            /^\/aircannect\/backups\/(ac|airsense)\//.test(entry.path || "")) {
          const restore = document.createElement("button");
          restore.className = "btn";
          restore.dataset.action = "backup.preview";
          restore.dataset.storageAction = "restore";
          restore.dataset.path = entry.path;
          i18n.text(restore, i18n.message("backup.restore"));
          actions.appendChild(restore);
        }
        row.appendChild(select);
        row.appendChild(info);
        row.appendChild(actions);
        root.appendChild(row);
      });
      storageSelectionUi();
    }

    function updateStorageAccess() {
      const local = storageUsbState === "local";
      document.getElementById("storageTherapyMsg").classList.toggle("warn",
        local && storageBrowserPaused);

      if (!local || storageBrowserPaused) {
        storageListController?.abort();
        clearStorageListing();
        storageSetBadge(local ? i18n.message("ui.therapy") : "USB", "warn");
      } else {
        storageRefreshOnOpen = true;
        refreshStorageIfVisible();
      }
    }

    function refreshStorageIfVisible() {
      if (!storageRefreshOnOpen || document.hidden || !AirCANnect.pages.isActive("storage")) return;

      storageRefreshOnOpen = false;
      loadStorageList(true);
    }

    function applyStorageBrowserPause(paused) {
      if (typeof paused !== "boolean" || paused === storageBrowserPaused) return;
      storageBrowserPaused = paused;
      if (storageUsbState === "local") updateStorageAccess();
    }

    async function loadStorageList(reset, result = null) {
      if (result) AirCANnect.ui.message("storageMsg", result.text, result.ok, true);
      if (storageBrowserPaused || storageUsbState !== "local") return;
      storageListController?.abort();
      const controller = new AbortController();
      storageListController = controller;

      if (reset) clearStorageListing();
      storageSetBadge(i18n.message("ui.loading"), "warn");
      try {
        const data = await fetchStorageList(storagePath,
          storageOffset, storageLimit, reset, controller.signal);
        if (controller.signal.aborted) return;
        renderStorageList(data);
        if (result) AirCANnect.ui.message("storageMsg", result.text, result.ok, !result.ok);
        else AirCANnect.ui.clearMessage("storageMsg");
      } catch (error) {
        if (controller.signal.aborted) return;
        if (error.message === "storage_therapy_active") {
          applyStorageBrowserPause(true);
          return;
        }

        storageSetBadge(i18n.message("status.unavailable"), "bad");
        const detail = i18n.error(error);
        AirCANnect.ui.message("storageMsg",
          result ? i18n.join([result.text, " · ", detail]) : detail, false, true);
      } finally {
        if (storageListController === controller) storageListController = null;
      }
    }

    function storageUp() {
      if (storagePath === "/") return;
      openStoragePath(storageParentPath(storagePath));
    }

    function storagePrevPage() {
      storageOffset = Math.max(0, storageOffset - storageLimit);
      storageClearSelection();
      loadStorageList(false);
    }

    function storageNextPage() {
      if (storageNextOffset === null) return;
      storageOffset = storageNextOffset;
      storageClearSelection();
      loadStorageList(false);
    }

    async function storageDownload(path, messageId) {
      const target = messageId || "storageMsg";
      AirCANnect.ui.message(target, i18n.message("storage.prepare_download"), true, false);
      try {
        await AirCANnect.files.download(path);
        AirCANnect.ui.message(target, i18n.message("storage.download_started"), true, false);
      } catch (error) {
        AirCANnect.ui.message(target, i18n.error(error), false, true);
      }
    }

    async function storageRenamePath(base, currentName, title) {
      return AirCANnect.files.rename(base, currentName, title);
    }

    async function storageRenameEntry(entry) {
      if (!entry || !entry.name || storageRenameBusy) return;

      storageRenameBusy = true;
      storageSelectionUi();
      AirCANnect.ui.message("storageMsg", i18n.message(
        "storage.renaming", {name: entry.name}), true, false);
      try {
        const renamed = await storageRenamePath(storagePath, entry.name);
        if (!renamed) {
          AirCANnect.ui.clearMessage("storageMsg");
          return;
        }

        await loadStorageList(true, {
          text: i18n.message("storage.renamed", {name: entry.name, renamed}), ok: true,
        });
      } catch (error) {
        await loadStorageList(true, {text: i18n.error(error), ok: false});
      } finally {
        storageRenameBusy = false;
        storageSelectionUi();
      }
    }

    function storageArchiveSetBusy(busy) {
      storageArchiveBusy = !!busy;
      storageSelectionUi();
    }

    function storageDeleteSetBusy(busy) {
      storageDeleteBusy = !!busy;
      storageSelectionUi();
    }

    function storageUploadSetBusy(busy) {
      storageUploadBusy = !!busy;
      const progress = document.getElementById("storageUploadProgress");
      if (progress) progress.hidden = !storageUploadBusy;
      storageSelectionUi();
    }

    function storageUploadProgress(name, committed, total, fileIndex, fileCount) {
      AirCANnect.ui.uploadProgress("storageUpload", name, committed, total,
        fileIndex, fileCount);
    }

    function storageChooseUpload() {
      if (storageUploadBusy) return;
      const input = document.getElementById("storageUploadInput");
      if (input) input.click();
    }

    function storageFilesSelected(input) {
      const files = input && input.files ? Array.from(input.files) : [];
      if (input) input.value = "";
      if (!files.length || storageUploadBusy) return;

      const directory = storagePath;
      const queue = files.map((file) => ({file, directory}));
      storageUploadQueue(queue);
    }

    async function storageUploadQueue(queue) {
      const operation = AirCANnect.uploads.begin();
      if (!operation) {
        AirCANnect.ui.message(
          "storageMsg", i18n.message("storage.upload_busy"), false, true);
        return;
      }

      storageUploadOperation = operation;
      storageUploadSetBusy(true);
      let uploaded = 0;
      try {
        for (let index = 0; index < queue.length; index++) {
          if (operation.cancelled) break;
          const item = queue[index];
          storageUploadProgress(item.file.name, 0, item.file.size,
            index, queue.length);
          if (await operation.file(item.file, item.directory, {
              fileIndex: index,
              fileCount: queue.length,
              progress: storageUploadProgress,
            })) {
            uploaded++;
            await loadStorageList(true);
          }
        }
        if (operation.cancelled) {
          AirCANnect.ui.message("storageMsg", i18n.message("storage.upload_cancelled"), true, false);
        } else {
          AirCANnect.ui.message("storageMsg", i18n.message(
            "storage.uploaded", {count: uploaded}), true, false);
        }
      } catch (error) {
        if (error.message === "upload_cancelled") {
          AirCANnect.ui.message("storageMsg", i18n.message("storage.upload_cancelled"), true, false);
        } else {
          AirCANnect.ui.message("storageMsg", i18n.error(error), false, true);
        }
      } finally {
        operation.close();
        if (storageUploadOperation === operation) storageUploadOperation = null;
        storageUploadSetBusy(false);
      }
    }

    async function storageCancelUpload() {
      const operation = storageUploadOperation;
      if (!operation) return;

      const button = document.getElementById("storageUploadCancelBtn");
      if (button) button.disabled = true;
      try {
        await operation.cancel();
      } catch (_) {
      } finally {
        if (button) button.disabled = false;
      }
    }

    function runtimeAgeText(ms) {
      const status = AirCANnect.snapshots.read("status").data;
      const current = status && Number(status.uptime) > 0 ?
        Number(status.uptime) * 1000 : 0;
      const value = Number(ms) || 0;
      if (!current || !value || current < value) return "";
      const age = Math.max(0, Math.round((current - value) / 1000));
      return age < 5 ? i18n.message("storage.just_now") :
        i18n.message("storage.ago", {duration: AirCANnect.format.duration(age)});
    }

    function retryInText(ms) {
      const status = AirCANnect.snapshots.read("status").data;
      const current = status && Number(status.uptime) > 0 ?
        Number(status.uptime) * 1000 : 0;
      const value = Number(ms) || 0;
      if (!current || !value || value <= current) return "";
      return i18n.message("storage.retry_in", {duration:
        AirCANnect.format.duration(Math.ceil((value - current) / 1000))});
    }

    function syncDay(date) {
      return String(date || "--").replace(/^(\d{4})(\d{2})(\d{2})$/, "$1-$2-$3");
    }

    function syncLastText(data, configured) {
      if (!data || data.ok === false || !configured) return "--";
      const seen = Number(data.last_sync_files_seen) || 0;
      const uploaded = Number(data.last_sync_files_uploaded) || 0;
      const failed = Number(data.last_sync_files_failed) || 0;
      const bytes = Number(data.last_sync_bytes_uploaded) || 0;
      const when = AirCANnect.format.modified(data.last_sync_epoch);
      const warnings = data.rejected_days || data.failed_oximetry_files || data.invalid_journals;
      if (!when && !seen && !uploaded && !warnings) return "--";
      const parts = [when || i18n.message("storage.completed")];
      function datedWarning(key, count, date) {
        if (!count) return;
        parts.push(i18n.message(key, {count, day: syncDay(date)}));
      }

      datedWarning("storage.rejected_days", data.rejected_days, data.first_rejected_day);
      datedWarning("storage.rejected_oximetry", data.failed_oximetry_files, data.first_failed_oximetry_day);
      if (data.first_invalid_day) {
        const count = data.invalid_journals - (data.undated_journals || 0);
        datedWarning("storage.damaged_imports", count, data.first_invalid_day);
      }
      if (data.undated_journals) {
        parts.push(i18n.message("storage.undated_imports", {count: data.undated_journals}));
      }
      if (data.invalid_journals) {
        parts.push(i18n.message("storage.reimport_warning"));
      }
      if (failed) {
        parts.push(i18n.message("storage.failed_files", {count: failed}));
      } else if (uploaded) {
        parts.push(i18n.message("storage.uploaded_size", {
          count: uploaded, size: AirCANnect.i18n.bytes(bytes),
        }));
      } else if (seen && !warnings) {
        parts.push(i18n.message("storage.up_to_date"));
      }
      return i18n.join(parts, ", ");
    }

    function syncStatusActive(data) {
      if (!data || data.ok === false) return false;
      return data.state === "working" || data.state === "pending" ||
        !!data.pending;
    }

    function syncHasNotice(data) {
      return data.rejected_reason || data.rejected_oximetry_reason || data.oximetry_requires_premium;
    }

    function syncWaitText(data) {
      const reason = data?.wait_reason;
      if (!reason || !data.configured || data.enabled === false) return null;
      if (data.state === "error") {
        return reason === "tls_heap" ? i18n.message("storage.waiting_tls") : null;
      }
      if (!syncStatusActive(data)) return null;

      if (Object.hasOwn(destinations, reason)) {
        return i18n.message("storage.waiting_export", {name: destinations[reason].name});
      }
      switch (reason) {
        case "network": return i18n.message("storage.waiting_network");
        case "storage_usb": return i18n.message("error.storage_usb");
        case "storage_unavailable": return i18n.message("error.storage_unavailable");
        case "storage_busy": return i18n.message("storage.waiting_storage");
        case "idle": return i18n.message("storage.waiting_idle");
        case "therapy": return i18n.message("storage.waiting_therapy");
        case "edf_finalization": return i18n.message("storage.waiting_edf");
        case "realtime": return i18n.message("storage.waiting_live");
        case "report": return i18n.message("storage.waiting_reports");
        case "update_check": return i18n.message("storage.waiting_update_check");
        case "firmware": return i18n.message("storage.waiting_firmware");
        default: return i18n.message("status.queued");
      }
    }

    function syncBadgeText(data, configured, wait) {
      if (!data || data.ok === false) return "--";
      if (data.enabled === false) return i18n.message("ui.off");
      if (!configured) return i18n.message("storage.setup");
      const state = data.state || "unknown";
      if (wait) return i18n.message("status.queued");
      if (data.checking) return i18n.message("storage.checking");
      if (state === "working") return i18n.message("storage.syncing");
      if (state === "pending") return i18n.message("status.queued");
      if (state === "error") return i18n.message("storage.error");
      if (state === "disabled") return i18n.message("ui.off");
      if (data.rejected_reason || data.rejected_oximetry_reason) return i18n.message("storage.rejections");
      if (data.oximetry_requires_premium) return i18n.message("storage.cpap_only");
      return i18n.message("status.ready");
    }

    function syncBadgeClass(data, configured, wait) {
      const state = data && data.state ? data.state : "unknown";
      if (data?.enabled === false) return "badge";
      if (wait) return "badge warn";
      if (state === "error") return "badge bad";
      if (!configured || state === "working" || state === "pending" || syncHasNotice(data)) {
        return "badge warn";
      }
      return "badge good";
    }

    function showSyncResult(target, data, wait) {
      const {body, resultRow, endpointRow} = target;
      const active = wait || target.busy || data?.checking;
      const error = !data || data.ok === false || (!wait && data.state === "error");
      const warning = target.configured && (syncHasNotice(data) || data.files_failed);

      const detail = error && data?.state === "error" && target.configured ?
        data.error || i18n.message("storage.export_failed", {name: target.name}) : "";
      i18n.text(resultRow.querySelector(".export-error"), i18n.error(detail));

      // Keep the same translated status visible above the collapsed details.
      if (error || active || warning) {
        resultRow.className = "export-notice msg " + (error ? "err" : active ? "progress" : "warn");
        if (resultRow.parentElement !== body) body.prepend(resultRow);
      } else if (resultRow.parentElement === body) {
        resultRow.className = "row";
        endpointRow.after(resultRow);
      }
    }

    async function queueSyncAction(target, checking) {
      const {name, msg, account} = target;
      const action = checking ? "check" : "start";
      const message = checking ? (account ? "storage.account_checking" : "storage.file_checking") :
        "storage.export_starting";
      target.checking = checking;
      target.busy = true;
      target.checkDeferred = true;
      storageSelectionUi();
      AirCANnect.ui.message(msg, i18n.message(message, {name}), true, false);

      try {
        const response = await AirCANnect.http.request(
          "/api/export/" + action + "?target=" + encodeURIComponent(target.id),
          {method: "POST", cache: "no-store"});
        const text = await response.text();
        if (!response.ok) throw new Error(storageErrorText(text, response.status));
      } catch (error) {
        target.busy = false;
        target.checkDeferred = false;
        await loadSyncStatus(target);
        if (target.busy) {
          AirCANnect.ui.message(msg, i18n.message("storage.export_busy", {name}), true, false);
        } else {
          AirCANnect.ui.message(msg, i18n.error(error), false, true);
        }
      }
    }

    function fileSyncError(error) {
      const text = String(error || "");
      if (!text) return i18n.message("storage.sync_failed");
      if (/3ERR_(ACCES|PERM|ROFS)/.test(text)) return i18n.message("storage.nfs_denied");
      if (/3ERR_NOENT|nfs_directory_missing|nfs_not_directory/.test(text)) return i18n.message("storage.path_not_found");
      if (/timed out|timeout/i.test(text)) return i18n.message("storage.connection_timeout");
      if (/auth|access|denied|logon/i.test(text)) return i18n.message("storage.authentication_failed");
      if (/resolve|address|host/i.test(text)) return i18n.message("storage.host_not_found");
      if (/No such file|not found|PATH_NOT_FOUND/i.test(text)) return i18n.message("storage.path_not_found");
      return text.replace(/^[a-z_]+:/i, "");
    }

    function checkingShare(data) {
      return data.checking || data.pending_reason === "manual_reconcile" ||
        data.pending_reason === "full_reconcile" ||
        (data.state === "working" && data.last_run_reconcile);
    }

    function fileSyncResultText(data, id) {
      if (!data || data.ok === false) return i18n.message("status.unavailable");
      if (!data.configured) return i18n.message(id === "nfs" ? "storage.configure_nfs" : "storage.configure_smb");
      const state = data.state || "unknown";
      const seen = Number(data.files_seen) || 0;
      const uploaded = Number(data.files_uploaded) || 0;
      const skipped = Number(data.files_skipped) || 0;
      const failed = Number(data.files_failed) || 0;
      const verify = !!data.last_run_verify ||
        data.pending_reason === "startup_check";
      if (state === "working") {
        if (checkingShare(data)) {
          return seen ? i18n.message("storage.checking_share_count", {count: seen}) :
            i18n.message("storage.checking_share");
        }
        if (verify) return i18n.message("storage.checking_latest");
        return seen ? i18n.message("storage.checking_files", {count: seen}) :
          i18n.message("storage.starting_sync");
      }
      if (state === "pending") {
        if (checkingShare(data)) {
          return data.network_available ? i18n.message("storage.waiting_share") :
            i18n.message("storage.waiting_network");
        }
        if (data.pending_reason === "startup_check") {
          return data.network_available ? i18n.message("storage.checking_latest") :
            i18n.message("storage.waiting_network");
        }
        return i18n.message("storage.waiting_sync");
      }
      if (state === "error") {
        if (verify && !data.last_run_reconcile) return fileSyncError(data.error || data.last_error);
        const retry = retryInText(data.retry_due_ms);
        const age = runtimeAgeText(data.updated_ms);
        return i18n.message("storage.last_failed", {
          age, error: fileSyncError(data.error || data.last_error), retry,
        });
      }
      if (!data.started_ms) return i18n.message("storage.not_checked");
      const age = runtimeAgeText(data.updated_ms);
      const when = age ? i18n.join([" ", age]) : "";
      if (data.last_run_verify) {
        if (seen) {
          return i18n.message("storage.checked_count", {
            label: i18n.message(data.last_run_reconcile ?
              "storage.share_checked" : "storage.latest_checked"),
            when, count: seen,
          });
        }
        return i18n.join([i18n.message(data.last_run_reconcile ?
          "storage.share_reachable" : "storage.endpoint_reachable"), when]);
      }
      if (failed) {
        return i18n.message("storage.finished_failed", {when, count: failed});
      }
      if (uploaded) {
        return i18n.message("storage.synced", {when, count: uploaded,
          size: AirCANnect.i18n.bytes(Number(data.bytes_uploaded) || 0)});
      }
      if (seen && skipped === seen) {
        return i18n.message("storage.verified", {when, count: seen});
      }
      return seen ? i18n.message("storage.checked", {when, count: seen}) :
        i18n.message("status.ready");
    }

    function fileSyncNowText(data) {
      if (!data || data.ok === false) return "--";
      if (!data.enabled || !data.configured) return "--";
      const state = data.state || "unknown";
      if (state === "working") {
        if (checkingShare(data)) {
          return data.current_path ? i18n.message("storage.checking_path", {path: data.current_path}) :
            i18n.message("storage.checking_share");
        }
        if (data.last_run_verify) return i18n.message("storage.checking_latest");
        return data.current_path ? i18n.message("storage.syncing_path", {path: data.current_path}) : i18n.message("storage.syncing");
      }
      if (state === "pending") {
        if (!data.network_available) return i18n.message("storage.waiting_network");
        return i18n.message("status.queued");
      }
      if (state === "error") return retryInText(data.retry_due_ms) || "--";
      return "--";
    }

    function accountEndpointText(data, name) {
      if (!data || data.ok === false) return "--";
      if (!data.configured && data.enabled !== false) return i18n.message("storage.configure_account", {name});
      const team = data.team_id || data.configured_team_id;
      return team ? i18n.message("storage.team", {team: String(team)}) : i18n.message("storage.account", {name});
    }

    function accountFriendlyError(error) {
      const text = String(error || "");
      if (!text) return i18n.message("storage.sync_failed");
      if (/tls_heap|heap/i.test(text)) return i18n.message("storage.tls_heap");
      if (/auth|unauthor|token|http_40[13]/i.test(text)) return i18n.message("storage.authentication_failed");
      if (/connect|timed out|timeout/i.test(text)) return i18n.message("storage.connection_failed");
      if (/team/i.test(text)) return i18n.message("storage.team_not_found");
      return text.replace(/^[a-z_]+:/i, "");
    }

    function accountSyncResultText(data, name) {
      if (!data || data.ok === false) return i18n.message("status.unavailable");
      if (!data.configured) return i18n.message("storage.configure_account", {name});
      const state = data.state || "unknown";
      const seen = Number(data.files_seen) || 0;
      const uploaded = Number(data.files_uploaded) || 0;
      const failed = Number(data.files_failed) || 0;
      if (data.checking) return i18n.message("storage.account_checking", {name});
      if (state === "working") {
        if (data.phase) {
          return uploaded ? i18n.message("storage.uploaded_size", {
            count: uploaded, size: i18n.bytes(Number(data.bytes_uploaded) || 0),
          }) : accountSyncNowText(data);
        }
        if (uploaded) {
          return i18n.message("storage.uploading", {count: uploaded});
        }
        return seen ? i18n.message("storage.checking_files", {count: seen}) :
          i18n.message("storage.connecting_account", {name});
      }
      if (state === "pending") {
        return data.network_available ? i18n.message("storage.waiting_sync") :
          i18n.message("storage.waiting_network");
      }
      if (state === "error") {
        const age = runtimeAgeText(data.updated_ms);
        const retry = retryInText(data.retry_due_ms);
        return i18n.message("storage.last_failed", {
          age, error: accountFriendlyError(data.error), retry,
        });
      }
      if (syncHasNotice(data)) {
        const notices = [];
        if (data.rejected_reason) notices.push(i18n.message("storage.cpap_refused", {
          day: syncDay(data.rejected_day), reason: data.rejected_reason,
        }));
        if (data.rejected_oximetry_reason) notices.push(i18n.message("storage.oximetry_refused", {
          day: syncDay(data.rejected_oximetry_day), reason: data.rejected_oximetry_reason,
        }));
        if (data.oximetry_requires_premium) notices.push(i18n.message("storage.oximetry_premium"));
        return i18n.join(notices, " ");
      }
      if (!data.started_ms && !data.last_check_epoch) return i18n.message("storage.not_checked");
      if (failed) {
        return i18n.message("storage.finished_failed", {when: "", count: failed});
      }
      if (uploaded) {
        return i18n.message("storage.synced", {when: "", count: uploaded,
          size: AirCANnect.i18n.bytes(Number(data.bytes_uploaded) || 0)});
      }
      if (seen && Number(data.files_skipped) === seen) {
        return i18n.message("storage.verified", {when: "", count: seen});
      }
      return i18n.message("status.ready");
    }

    const cloudPhases = {
      checking: "storage.checking",
      recovering: "storage.checking_imports",
      scanning: "storage.scanning_files",
      oximetry: "storage.checking_oximetry",
      preparing: "storage.preparing",
      saving: "storage.saving_progress",
      creating: "storage.creating_import",
      uploading: "storage.uploading_batch",
      processing: "storage.processing_import",
      verifying: "storage.verifying_import",
      confirming: "storage.saving_confirmations",
    };

    function accountSyncNowText(data) {
      if (!data || data.ok === false || !data.configured) return "--";
      const state = data.state || "unknown";
      if (state === "working") {
        if (Object.hasOwn(cloudPhases, data.phase)) {
          const parts = [i18n.message(cloudPhases[data.phase])];
          if (data.day) {
            const first = data.previous_day ? syncDay(data.previous_day) + " – " : "";
            parts.push(first + syncDay(data.day));
          }
          if (data.file_number) {
            parts.push(i18n.message("storage.batch_file", {number: data.file_number, total: data.file_count}));
          } else if (data.file_count) {
            parts.push(i18n.message("storage.file_count", {count: data.file_count}));
          }
          if (data.phase === "uploading" && data.current_path) parts.push(data.current_path.split("/").pop());
          return i18n.join(parts, " · ");
        }
        if (data.import_status) return i18n.message("storage.import_status", {
          status: data.import_status,
        });
        return data.current_path ? i18n.message("storage.uploading_path", {path: data.current_path}) :
          i18n.message("storage.working");
      }
      if (state === "pending") {
        return data.network_available ? i18n.message("status.queued") : i18n.message("storage.waiting_network");
      }
      if (state === "error") return retryInText(data.retry_due_ms) || "--";
      return "--";
    }

    function renderSyncActivity(target, data, wait) {
      const {account, id, status, name} = target;
      const result = wait || (account ? accountSyncResultText(data, name) : fileSyncResultText(data, id));
      AirCANnect.ui.text(status + "Result", data?.enabled === false ? i18n.message("ui.off") : result);
      AirCANnect.ui.text(status + "Current", wait || (account ? accountSyncNowText(data) : fileSyncNowText(data)));
    }

    function applySyncStatus(target, data) {
      const {account, status, msg, name} = target;
      const wasBusy = target.busy;
      const active = syncStatusActive(data);

      // SSE can repeat the last idle snapshot after a click. A short check
      // can also finish between snapshots, with only updated_ms changing.
      if (wasBusy && !active && data?.configured && data.enabled !== false &&
          target.settledMs != null && target.settledMs === data.updated_ms) return;

      // The upload can still be queued after the account check succeeds.
      const checked = wasBusy && target.checking && data?.ready && data.last_check_epoch &&
        data.last_check_epoch !== target.lastStatus?.last_check_epoch;
      target.lastStatus = data;
      target.settledMs = active ? null : data?.updated_ms;
      target.busy = active;
      target.configured = !!data?.configured && data.enabled !== false;
      const hasCheck = typeof data?.ready === "boolean";
      target.waitForCheck = hasCheck && (!data.ready || data.state === "error");
      target.checkDeferred = data?.check_deferred ?? active;
      if (active && (!wasBusy || checked || data.state === "working")) {
        target.checking = data.pending_reason === "startup_check" ||
          checkingShare(data) || data.last_run_verify;
      }

      const wait = syncWaitText(data);
      renderSyncActivity(target, data, wait);
      AirCANnect.ui.text(status + "Endpoint", account ? accountEndpointText(data, name) : data?.endpoint || "--");
      AirCANnect.ui.text(status + "Last", syncLastText(data, target.configured));
      const lastCheck = target.configured && AirCANnect.format.modified(data.last_check_epoch);
      AirCANnect.ui.text(status + "Check", lastCheck || "--");

      const badge = document.getElementById(status + "Badge");
      i18n.text(badge, syncBadgeText(data, target.configured, wait));
      badge.className = syncBadgeClass(data, target.configured, wait);
      showSyncResult(target, data, wait);

      if (!target.configured || data.state === "error") {
        AirCANnect.ui.clearMessage(msg);
      } else if (!target.busy && data.masks_error) {
        AirCANnect.ui.message(msg, i18n.message(
          "storage.mask_error", {error: i18n.error(data.masks_error)}), false, true);
      } else if (!target.busy && !target.checking && syncHasNotice(data)) {
        AirCANnect.ui.clearMessage(msg);
      } else if (checked || (wasBusy && !target.busy && data.state === "idle")) {
        const key = (checked || target.checking) ? (account ? "storage.account_checked" : "storage.file_checked") :
          "storage.export_complete";
        AirCANnect.ui.message(msg, i18n.message(key, {name}), true, false);
      }
    }

    async function loadSyncStatus(target) {
      const {serial} = AirCANnect.snapshots.read("exports");
      try {
        const response = await AirCANnect.http.request(
          "/api/export/status?target=" + encodeURIComponent(target.id), {cache: "no-store"});
        if (!response.ok) throw new Error(storageErrorText(await response.text(), response.status));
        const data = await response.json();
        if (serial !== AirCANnect.snapshots.read("exports").serial) return;
        applySyncStatus(target, data);
      } catch (error) {
        if (serial !== AirCANnect.snapshots.read("exports").serial) return;
        // An unchanged SSE snapshot will not be sent again after a failed GET.
        if (target.lastStatus) {
          AirCANnect.ui.message(target.msg, i18n.error(error), false, false);
        } else {
          applySyncStatus(target, null);
          AirCANnect.ui.text(target.status + "Result", i18n.error(error));
        }
      }
      storageSelectionUi();
    }

    function loadExportStatus(refresh) {
      const {data} = AirCANnect.snapshots.read("exports");
      for (const target of Object.values(destinations)) {
        if (refresh || !data?.[target.id]) loadSyncStatus(target);
      }
    }

    function storageArchiveDownload(id) {
      const link = document.createElement("a");
      link.href = "/api/storage/archive/download?id=" + encodeURIComponent(id);
      link.download = "archive.zip";
      document.body.appendChild(link);
      link.click();
      link.remove();
    }

    function storageArchiveStatusText(data) {
      const state = data && data.state ? data.state : "unknown";
      const filesDone = Number(data && data.files_done) || 0;
      const files = Number(data && data.files) || 0;
      const bytes = Number(data && data.bytes_done) || 0;
      const bytesSent = Number(data && data.bytes_sent) || 0;
      const estimate = Number(data && data.estimated_archive_bytes) || 0;
      if (state === "preparing") {
        return files > 0 ? i18n.message("storage.preparing_files", {count: files}) : i18n.message("storage.prepare_file_list");
      }
      if (state === "building") {
        const pct = estimate > 0 ? " " + Math.min(99, Math.floor(bytes * 100 / estimate)) + "%" : "";
        return i18n.message("storage.building", {done: filesDone, total: files, percent: pct});
      }
      if (state === "ready") return i18n.message("storage.archive_ready");
      if (state === "downloading") {
        if (estimate <= 0) return i18n.message("storage.downloading");
        const pct = Math.min(100, Math.floor(bytesSent * 100 / estimate));
        const sentMiB = i18n.numberMessage(bytesSent / (1024 * 1024), 1, 1);
        const totalMiB = i18n.numberMessage(estimate / (1024 * 1024), 1, 1);
        return i18n.message("storage.download_progress", {percent: pct,
          sent: sentMiB, total: totalMiB});
      }
      if (state === "error") return data && data.error ? data.error : i18n.message("storage.archive_failed");
      return state;
    }

    function storageApplyArchiveStatus(data) {
      const id = Number(storageArchiveJobId);
      if (!storageArchiveBusy || !id || !data) return;

      const state = data.state || "unknown";
      if (state === "idle" &&
          Number(storageArchiveDownloadStartedId) === id) {
        storageArchiveJobId = 0;
        storageArchiveDownloadStartedId = 0;
        storageArchiveSetBusy(false);
        AirCANnect.ui.message("storageMsg", i18n.message("storage.archive_downloaded"), true, false);
        return;
      }
      if (Number(data.id) !== id) return;

      AirCANnect.ui.message("storageMsg", storageArchiveStatusText(data),
        state !== "error", state === "error");
      if (state === "ready") {
        if (Number(storageArchiveDownloadStartedId) !== id) {
          storageArchiveDownloadStartedId = id;
          storageArchiveDownload(id);
        }
      } else if (state === "error" || state === "idle") {
        storageArchiveJobId = 0;
        storageArchiveDownloadStartedId = 0;
        storageArchiveSetBusy(false);
      }
    }

    function storageApplyDeleteStatus(data) {
      const id = Number(storageDeleteJobId);
      if (!storageDeleteBusy || !id || !data || Number(data.id) !== id) return;

      const state = data.state || "unknown";
      const text = storageDeleteStatusText(data);
      if (state === "done" || state === "error" || state === "idle") {
        storageDeleteJobId = 0;
        storageDeleteSetBusy(false);
        loadStorageList(true, {text, ok: state === "done"});
      } else {
        AirCANnect.ui.message("storageMsg", text, true, false);
      }
    }

    function applyStorageOperationSnapshot(data) {
      storageOperationData = data;
      applyStorageUsbStatus(data && data.usb);
      storageApplyArchiveStatus(data && data.archive);
      storageApplyDeleteStatus(data && data.delete);
    }

    function applyStorageUsbStatus(usb) {
      if (!usb) return;
      const previous = storageUsbState;
      storageUsbState = usb.state || "local";
      const row = document.getElementById("storageUsbRow");
      if (row) row.hidden = !usb.supported;
      const button = document.getElementById("storageUsbBtn");
      if (button) {
        const actions = {local: i18n.message("ui.share.sd.via.usb"), preparing: i18n.message("storage.usb_preparing"),
          shared: i18n.message("storage.usb_return"), returning: i18n.message("storage.usb_returning"),
          restoring: i18n.message("storage.usb_reloading"), error: i18n.message("storage.usb_retry")};
        i18n.text(button, storageUsbRequestPending ? i18n.message("storage.requesting")
          : actions[storageUsbState] || i18n.message("storage.usb_unavailable"));
        button.disabled = storageUsbRequestPending ||
          !["local", "shared", "error"].includes(storageUsbState);
      }
      const labels = {local: i18n.message("storage.local"), preparing: i18n.message("storage.preparing"),
        shared: i18n.message("storage.usb_rw"), returning: i18n.message("storage.returning"),
        restoring: i18n.message("storage.reloading"), error: i18n.message("status.unavailable")};
      AirCANnect.ui.text("storageUsbStatus", labels[storageUsbState] || storageUsbState);
      if (usb.error) AirCANnect.ui.message("storageUsbMsg", usb.error, false, true);
      else AirCANnect.ui.clearMessage("storageUsbMsg");

      if (previous !== storageUsbState) updateStorageAccess();
      storageSelectionUi();
    }

    async function storageSetUsb(enabled) {
      const question = enabled
        ? i18n.message("storage.usb_confirm")
        : i18n.message("storage.usb_unmount");
      if (!confirm(i18n.format(question))) {
        applyStorageUsbStatus(storageOperationData && storageOperationData.usb);
        return;
      }

      storageUsbRequestPending = true;
      applyStorageUsbStatus(storageOperationData && storageOperationData.usb);
      let failure = "";
      try {
        const response = await AirCANnect.http.request("/api/storage/usb", {
          method: "POST", headers: {"Content-Type": "application/json"},
          body: JSON.stringify({enabled}),
        });
        if (!response.ok) throw new Error(storageErrorText(await response.text(), response.status));
      } catch (error) {
        failure = error.message;
      } finally {
        storageUsbRequestPending = false;
        applyStorageUsbStatus(storageOperationData && storageOperationData.usb);
        if (failure) AirCANnect.ui.message("storageUsbMsg", failure, false, true);
      }
    }

    async function storageStartArchive(url, options) {
      storageArchiveJobId = 0;
      storageArchiveDownloadStartedId = 0;
      storageArchiveSetBusy(true);
      AirCANnect.ui.message("storageMsg", i18n.message("storage.starting_archive"), true, false);
      try {
        const response = await AirCANnect.http.request(url, Object.assign({
          method: "POST",
          cache: "no-store",
        }, options || {}));
        const text = await response.text();
        if (!response.ok) throw new Error(storageErrorText(text, response.status));
        const data = JSON.parse(text);
        const id = Number(data.id);
        if (!id) throw new Error("bad_archive_id");
        storageArchiveJobId = id;
        applyStorageOperationSnapshot(storageOperationData);
      } catch (error) {
        storageArchiveJobId = 0;
        storageArchiveDownloadStartedId = 0;
        storageArchiveSetBusy(false);
        AirCANnect.ui.message("storageMsg", i18n.error(error), false, true);
      }
    }

    async function storageArchivePath(path) {
      if (!path) return;
      await storageStartArchive(
        "/api/storage/archive/start?path=" + encodeURIComponent(path));
    }

    async function storageArchiveSelected() {
      const selected = storageEntries
        .filter((entry) => entry && storageSelectedNames.has(entry.name))
        .map((entry) => entry.name);
      if (!selected.length) {
        AirCANnect.ui.message("storageMsg", i18n.message("storage.select_first"), false, true);
        return;
      }
      await storageStartArchive("/api/storage/archive/start", {
        headers: {"Content-Type": "application/json"},
        body: JSON.stringify({base: storagePath, items: selected}),
      });
    }

    function storageDeleteStatusText(data) {
      const state = data && data.state ? data.state : "unknown";
      const rootsDone = Number(data && data.roots_done) || 0;
      const roots = Number(data && data.roots) || 0;
      const files = Number(data && data.files_deleted) || 0;
      const dirs = Number(data && data.dirs_deleted) || 0;
      if (state === "deleting") {
        return i18n.message("storage.deleting", {
          done: rootsDone, total: roots, removed: files + dirs,
        });
      }
      if (state === "done") return i18n.message("storage.delete_complete");
      if (state === "error") return data && data.error ? data.error : i18n.message("storage.delete_failed");
      return state;
    }

    async function storageDeleteSelected() {
      const selected = storageEntries
        .filter((entry) => entry && storageSelectedNames.has(entry.name))
        .map((entry) => entry.name);
      if (!selected.length) {
        AirCANnect.ui.message("storageMsg", i18n.message("storage.select_first"), false, true);
        return;
      }
      if (!confirm(i18n.t("storage.delete_confirm"))) return;
      storageDeleteJobId = 0;
      storageDeleteSetBusy(true);
      AirCANnect.ui.message("storageMsg", i18n.message("storage.starting_delete"), true, false);
      try {
        const response = await AirCANnect.http.request("/api/storage/delete/start", {
          method: "POST",
          cache: "no-store",
          headers: {"Content-Type": "application/json"},
          body: JSON.stringify({base: storagePath, items: selected}),
        });
        const text = await response.text();
        if (!response.ok) throw new Error(storageErrorText(text, response.status));
        const data = JSON.parse(text);
        const id = Number(data.id);
        if (!id) throw new Error("bad_delete_id");
        storageDeleteJobId = id;
        applyStorageOperationSnapshot(storageOperationData);
      } catch (error) {
        storageDeleteJobId = 0;
        storageDeleteSetBusy(false);
        await loadStorageList(true, {text: i18n.error(error), ok: false});
      }
    }

    AirCANnect.actions.register("storage.up", () => storageUp());
    AirCANnect.actions.register("storage.open-path", (_event, element) => {
      storageRefreshOnOpen = true;
      openStoragePath(element.dataset.path || "/");
    });
    AirCANnect.actions.register("storage.go", () => {
      openStoragePath(document.getElementById("storagePath").value);
    });
    AirCANnect.actions.register("storage.sort", (_event, element) => {
      storageSort = element.value;
      storageOffset = 0;
      storageClearSelection();
      loadStorageList(false);
    });
    AirCANnect.actions.register("storage.usb", () =>
      storageSetUsb(storageUsbState === "local"));
    AirCANnect.actions.register("storage.upload-choose", () =>
      storageChooseUpload());
    AirCANnect.actions.register("storage.refresh", () =>
      loadStorageList(true));
    AirCANnect.actions.register("storage.upload-files", (_event, element) =>
      storageFilesSelected(element));
    AirCANnect.actions.register("storage.upload-cancel", () =>
      storageCancelUpload());
    AirCANnect.actions.register("storage.select-all", (_event, element) =>
      storageToggleSelectAll(element.checked));
    AirCANnect.actions.register("storage.delete-selected", () =>
      storageDeleteSelected());
    AirCANnect.actions.register("storage.archive-selected", () =>
      storageArchiveSelected());
    AirCANnect.actions.register("storage.prev", () => storagePrevPage());
    AirCANnect.actions.register("storage.next", () => storageNextPage());
    AirCANnect.actions.register("sync.start", (_event, button) =>
      queueSyncAction(destinations[button.dataset.value], false));
    AirCANnect.actions.register("sync.check", (_event, button) =>
      queueSyncAction(destinations[button.dataset.value], true));
    AirCANnect.pages.onLoad("sync", (refresh) => {
      renderEdfOverview(AirCANnect.snapshots.read("status").data);
      loadExportStatus(refresh);
    });
    document.addEventListener("visibilitychange", refreshStorageIfVisible);
    AirCANnect.pages.onLeave("storage", () => storageListController?.abort());
    AirCANnect.pages.onLoad("storage", (refresh) => {
      const path = new URLSearchParams(location.hash.split("?")[1]).get("path") || "/";
      if (path !== storagePath) {
        storagePath = path;
        clearStorageListing();
      }
      document.getElementById("storagePath").value = path;
      if (storageRefreshOnOpen) refreshStorageIfVisible();
      else loadStorageList(refresh);
      loadExportStatus(false);
    });
    AirCANnect.events.subscribe("exports", (data) => {
      for (const target of Object.values(destinations)) {
        if (data[target.id]) applySyncStatus(target, data[target.id]);
      }
      storageSelectionUi();
    });
    AirCANnect.events.subscribe(
      "storage_operation", applyStorageOperationSnapshot);
    AirCANnect.snapshots.subscribe("status", (status) => {
      applyStorageBrowserPause(status.storage_browser_paused);
      renderEdfOverview(status);
      for (const target of Object.values(destinations)) {
        const data = target.lastStatus;
        if (data?.state === "error" || (!target.account && data?.state === "idle" && data.started_ms)) {
          renderSyncActivity(target, data, syncWaitText(data));
        }
      }
    }, true);
})();
