"use client";

import React, { useEffect, useState, useRef, useCallback, useMemo } from "react";
import { useRouter } from "next/navigation";
import type { MqttClient } from "mqtt";
import {
  ChevronRight,
  Sun,
  Moon,
  Pause,
  Play,
  Trash2,
  Download,
  ArrowDownToLine,
  Radio,
  WifiOff,
  Loader2,
  Terminal,
} from "lucide-react";
import { useAuth } from "@/lib/authContext";
import { createBrowserMqttClient } from "@/lib/mqttClient";
import { SideMenu } from "@/components/SideMenu";
import { ChangePasswordModal } from "@/components/ChangePasswordModal";

interface BrokerConfig {
  host: string;
  port: number;
  username: string;
  password: string;
  topicTelemetry: string;
}

interface CanRawRow {
  seq: number;
  ts: number;
  proto: "SAE" | "ISO";
  frameType: "EXT" | "STD";
  canId: string;
  code: string;
  param: string;
  dlc: number;
  hex: string;
}

interface IncomingRawBatch {
  proto?: string;
  f?: Array<{
    k?: string;
    c?: string;
    id?: string;
    dlc?: number;
    d?: string;
  }>;
}

const DEFAULT_BROKER: BrokerConfig = {
  host:
    process.env.NEXT_PUBLIC_EMQX_BROKER_HOST ||
    process.env.NEXT_PUBLIC_EMQX_HOST ||
    "broker.emqx.io",
  port:
    Number(
      process.env.NEXT_PUBLIC_EMQX_BROKER_PORT ||
        process.env.NEXT_PUBLIC_EMQX_PORT
    ) || 8084,
  username:
    process.env.NEXT_PUBLIC_EMQX_USERNAME ||
    process.env.NEXT_PUBLIC_EMQX_USER ||
    "",
  password:
    process.env.NEXT_PUBLIC_EMQX_PASSWORD ||
    process.env.NEXT_PUBLIC_EMQX_PASS ||
    "",
  topicTelemetry:
    process.env.NEXT_PUBLIC_MQTT_TOPIC_TELEMETRY || "cat950l/telemetry",
};

const MAX_BUFFER_ROWS = 600;
const STORAGE_KEY = "cat950l-canraw-log";
const PARAM_OPTIONS = ["ALL", "RPM", "LOAD", "TEMP", "MAP", "SPD", "VOLT"] as const;

function formatTraceClock(ms: number): string {
  const d = new Date(ms);
  const pad2 = (n: number) => String(n).padStart(2, "0");
  const pad3 = (n: number) => String(n).padStart(3, "0");
  return `${pad2(d.getHours())}:${pad2(d.getMinutes())}:${pad2(d.getSeconds())}.${pad3(d.getMilliseconds())}`;
}

function formatFileTimestamp(ms: number): string {
  const d = new Date(ms);
  const pad = (n: number) => String(n).padStart(2, "0");
  return `${d.getFullYear()}${pad(d.getMonth() + 1)}${pad(d.getDate())}-${pad(
    d.getHours()
  )}${pad(d.getMinutes())}${pad(d.getSeconds())}`;
}

export default function CanRawLogsPage() {
  const router = useRouter();
  const { user, token, isLoading: authLoading, logout } = useAuth();

  const [theme, setTheme] = useState<"light" | "dark">("dark");
  const [sideMenuOpen, setSideMenuOpen] = useState(false);
  const [changePasswordOpen, setChangePasswordOpen] = useState(false);

  const [broker, setBroker] = useState<BrokerConfig>(DEFAULT_BROKER);
  const [mqttConnected, setMqttConnected] = useState(false);
  const [rows, setRows] = useState<CanRawRow[]>([]);
  const [paused, setPaused] = useState(false);
  const [autoScroll, setAutoScroll] = useState(true);
  const [protoFilter, setProtoFilter] = useState<"ALL" | "SAE" | "ISO">("ALL");
  const [paramFilter, setParamFilter] = useState<(typeof PARAM_OPTIONS)[number]>("ALL");
  const [activeProto, setActiveProto] = useState<"SAE" | "ISO" | null>(null);

  const seqRef = useRef<number>(0);
  const pausedRef = useRef<boolean>(false);
  const scrollRef = useRef<HTMLDivElement | null>(null);
  const mqttClientRef = useRef<MqttClient | null>(null);

  useEffect(() => {
    pausedRef.current = paused;
  }, [paused]);

  useEffect(() => {
    if (!authLoading && !user) {
      router.replace("/login");
    }
  }, [authLoading, user, router]);

  // Sinkronisasi tema & konfigurasi broker + restore buffer sesi
  useEffect(() => {
    try {
      const savedTheme = localStorage.getItem("cat950l-theme");
      if (savedTheme === "light" || savedTheme === "dark") {
        setTheme(savedTheme);
        document.documentElement.classList.toggle("dark", savedTheme === "dark");
      } else {
        const isDark = document.documentElement.classList.contains("dark");
        setTheme(isDark ? "dark" : "light");
      }

      const savedBroker = localStorage.getItem("cat950l-broker");
      const savedPass = sessionStorage.getItem("cat950l-broker-pass") || "";
      if (savedBroker) {
        const parsed = JSON.parse(savedBroker) as Partial<BrokerConfig>;
        setBroker({
          host: parsed.host || DEFAULT_BROKER.host,
          port: Number(parsed.port) || DEFAULT_BROKER.port,
          username: parsed.username ?? DEFAULT_BROKER.username,
          password: savedPass || DEFAULT_BROKER.password,
          topicTelemetry: parsed.topicTelemetry || DEFAULT_BROKER.topicTelemetry,
        });
      }

      const cached = sessionStorage.getItem(STORAGE_KEY);
      if (cached) {
        const parsedRows = JSON.parse(cached) as CanRawRow[];
        if (Array.isArray(parsedRows) && parsedRows.length > 0) {
          setRows(parsedRows.slice(-MAX_BUFFER_ROWS));
          seqRef.current = parsedRows[parsedRows.length - 1].seq || parsedRows.length;
          setActiveProto(parsedRows[parsedRows.length - 1].proto);
        }
      }
    } catch {
      // Abaikan jika storage tidak tersedia
    }
  }, []);

  const toggleTheme = useCallback(() => {
    setTheme((prev) => {
      const next = prev === "dark" ? "light" : "dark";
      document.documentElement.classList.toggle("dark", next === "dark");
      try {
        localStorage.setItem("cat950l-theme", next);
      } catch {
        // ignore
      }
      return next;
    });
  }, []);

  // Subscribe ke topik cat950l/canraw
  useEffect(() => {
    if (!user) return;

    const topicBase = (broker.topicTelemetry || "cat950l/telemetry").trim();
    const topicCanRaw = topicBase.endsWith("/telemetry")
      ? topicBase.replace(/\/telemetry$/, "/canraw")
      : "cat950l/canraw";

    let client: MqttClient | null = null;
    try {
      client = createBrowserMqttClient({
        host: broker.host,
        port: broker.port,
        username: broker.username || undefined,
        password: broker.password || undefined,
      });
      mqttClientRef.current = client;

      client.on("connect", () => {
        setMqttConnected(true);
        client?.subscribe(topicCanRaw, { qos: 0 });
      });

      client.on("close", () => setMqttConnected(false));
      client.on("offline", () => setMqttConnected(false));
      client.on("error", () => setMqttConnected(false));

      client.on("message", (_topic, message) => {
        if (pausedRef.current) return;
        try {
          const batch = JSON.parse(message.toString()) as IncomingRawBatch;
          if (!batch || !Array.isArray(batch.f) || batch.f.length === 0) return;

          const proto: "SAE" | "ISO" = batch.proto === "ISO" ? "ISO" : "SAE";
          const frameType: "EXT" | "STD" = proto === "ISO" ? "STD" : "EXT";
          const baseTs = Date.now();

          const incoming: CanRawRow[] = batch.f.map((item, idx) => {
            seqRef.current += 1;
            return {
              seq: seqRef.current,
              ts: baseTs + idx,
              proto,
              frameType,
              canId: String(item.id || (proto === "ISO" ? "0x7E8" : "0x00000000")),
              code: String(item.c || "-"),
              param: String(item.k || "UNK"),
              dlc: typeof item.dlc === "number" ? item.dlc : 8,
              hex: String(item.d || "FF FF FF FF FF FF FF FF"),
            };
          });

          setActiveProto(proto);
          setRows((prev) => {
            const next = [...prev, ...incoming].slice(-MAX_BUFFER_ROWS);
            try {
              sessionStorage.setItem(STORAGE_KEY, JSON.stringify(next));
            } catch {
              // ignore quota errors
            }
            return next;
          });
        } catch {
          // Abaikan payload rusak
        }
      });
    } catch {
      setMqttConnected(false);
    }

    return () => {
      if (client) {
        client.end(true);
      }
      mqttClientRef.current = null;
      setMqttConnected(false);
    };
  }, [user, broker]);

  const filteredRows = useMemo(() => {
    return rows.filter((r) => {
      if (protoFilter !== "ALL" && r.proto !== protoFilter) return false;
      if (paramFilter !== "ALL" && r.param !== paramFilter) return false;
      return true;
    });
  }, [rows, protoFilter, paramFilter]);

  // Auto-scroll ke baris paling bawah saat frame baru masuk (gaya Cangaroo / SavvyCAN)
  useEffect(() => {
    if (!autoScroll || !scrollRef.current) return;
    scrollRef.current.scrollTop = scrollRef.current.scrollHeight;
  }, [filteredRows, autoScroll]);

  const handleTraceScroll = useCallback(() => {
    const el = scrollRef.current;
    if (!el) return;
    const distanceFromBottom = el.scrollHeight - el.scrollTop - el.clientHeight;
    if (distanceFromBottom > 40 && autoScroll) {
      setAutoScroll(false);
    } else if (distanceFromBottom <= 16 && !autoScroll) {
      setAutoScroll(true);
    }
  }, [autoScroll]);

  const scrollToBottom = useCallback(() => {
    setAutoScroll(true);
    if (scrollRef.current) {
      scrollRef.current.scrollTop = scrollRef.current.scrollHeight;
    }
  }, []);

  const handleClear = useCallback(() => {
    setRows([]);
    seqRef.current = 0;
    try {
      sessionStorage.removeItem(STORAGE_KEY);
    } catch {
      // ignore
    }
  }, []);

  const handleExportCsv = useCallback(() => {
    if (filteredRows.length === 0) return;
    const header = "Seq,Time,Protocol,Type,CAN_ID,Code,Param,DLC,Data_Hex";
    const lines = filteredRows.map(
      (r) =>
        `${r.seq},${formatTraceClock(r.ts)},${r.proto},${r.frameType},${r.canId},${r.code},${r.param},${r.dlc},"${r.hex}"`
    );
    const blob = new Blob([[header, ...lines].join("\n")], {
      type: "text/csv;charset=utf-8;",
    });
    const url = URL.createObjectURL(blob);
    const link = document.createElement("a");
    link.href = url;
    link.download = `can-trace-${formatFileTimestamp(Date.now())}.csv`;
    link.click();
    URL.revokeObjectURL(url);
  }, [filteredRows]);

  if (authLoading || !user) {
    return (
      <div className="min-h-screen flex items-center justify-center">
        <Loader2 className="w-7 h-7 animate-spin text-cat-yellow" />
      </div>
    );
  }

  return (
    <div className="min-h-screen flex flex-col">
      {/* Header */}
      <header className="sticky top-0 z-30 glass-elevated border-b border-[var(--glass-border)] px-3 sm:px-5 py-2.5">
        <div className="max-w-7xl mx-auto flex items-center justify-between gap-2">
          <div className="flex items-center gap-2.5 min-w-0">
            <button
              type="button"
              onClick={() => setSideMenuOpen(true)}
              className="p-1.5 sm:p-2 rounded-lg glass-subtle hover:bg-slate-500/10 active:scale-95 transition-all text-cat-yellow min-w-[36px] min-h-[36px] flex items-center justify-center cursor-pointer"
              aria-label="Buka Menu Navigasi"
              title="Buka Menu"
            >
              <ChevronRight className="w-5 h-5 text-cat-yellow" />
            </button>

            <div className="flex items-center shrink-0">
              <img
                src="/can-logo.png"
                alt="CAN Logo"
                className="h-6 sm:h-7 w-auto object-contain dark:hidden"
              />
              <img
                src="/can-logo-dark.png"
                alt="CAN Logo"
                className="h-6 sm:h-7 w-auto object-contain hidden dark:block"
              />
            </div>

            <div className="min-w-0">
              <h1
                className="font-display text-sm sm:text-base font-bold truncate leading-tight"
                style={{ color: "var(--text-primary)" }}
              >
                Log Data CAN
              </h1>
              <p
                className="text-[11px] truncate"
                style={{ color: "var(--text-muted)" }}
              >
                CAN Trace Monitor (SAE J1939 &amp; ISO 15765-4)
              </p>
            </div>
          </div>

          <div className="flex items-center gap-2 shrink-0">
            <span
              className={`inline-flex items-center gap-1.5 px-2.5 py-1 rounded-lg text-xs font-semibold border ${
                mqttConnected
                  ? "bg-emerald-500/10 text-emerald-600 dark:text-emerald-400 border-emerald-500/30"
                  : "bg-rose-500/10 text-rose-600 dark:text-rose-400 border-rose-500/30"
              }`}
            >
              {mqttConnected ? (
                <Radio className="w-3.5 h-3.5 animate-pulse" />
              ) : (
                <WifiOff className="w-3.5 h-3.5" />
              )}
              <span className="hidden sm:inline">
                {mqttConnected ? "MQTT Terhubung" : "Terputus"}
              </span>
            </span>

            {activeProto && (
              <span
                className={`px-2.5 py-1 rounded-lg text-xs font-mono font-bold border ${
                  activeProto === "ISO"
                    ? "bg-sky-500/10 text-sky-600 dark:text-sky-300 border-sky-500/30"
                    : "bg-amber-500/10 text-amber-700 dark:text-amber-300 border-amber-500/30"
                }`}
              >
                {activeProto === "ISO" ? "ISO 11-BIT" : "SAE 29-BIT"}
              </span>
            )}

            <button
              type="button"
              onClick={toggleTheme}
              className="p-2 rounded-lg glass-subtle hover:bg-slate-500/10 transition-colors min-w-[36px] min-h-[36px] flex items-center justify-center cursor-pointer"
              aria-label="Ubah Tema"
              title="Ubah Tema"
            >
              {theme === "dark" ? (
                <Sun className="w-4 h-4 text-cat-yellow" />
              ) : (
                <Moon className="w-4 h-4 text-slate-700" />
              )}
            </button>
          </div>
        </div>
      </header>

      {/* Main Trace Workspace */}
      <main className="flex-1 max-w-7xl w-full mx-auto px-3 sm:px-5 py-3 sm:py-4 flex flex-col gap-3 min-h-0">
        {/* Toolbar Kontrol */}
        <section className="glass-card p-3 flex flex-wrap items-center justify-between gap-2.5">
          <div className="flex flex-wrap items-center gap-2">
            <button
              type="button"
              onClick={() => setPaused((p) => !p)}
              className={`min-h-[36px] px-3 rounded-lg text-xs font-bold inline-flex items-center gap-1.5 transition-colors cursor-pointer ${
                paused
                  ? "bg-emerald-600 hover:bg-emerald-700 text-white"
                  : "bg-cat-yellow hover:bg-cat-yellowHover text-slate-950"
              }`}
            >
              {paused ? <Play className="w-3.5 h-3.5" /> : <Pause className="w-3.5 h-3.5" />}
              <span>{paused ? "Lanjut" : "Pause"}</span>
            </button>

            <button
              type="button"
              onClick={scrollToBottom}
              className={`min-h-[36px] px-3 rounded-lg text-xs font-semibold inline-flex items-center gap-1.5 border transition-colors cursor-pointer ${
                autoScroll
                  ? "bg-sky-500/15 text-sky-700 dark:text-sky-300 border-sky-500/35"
                  : "glass-subtle border-[var(--glass-border)]"
              }`}
              style={!autoScroll ? { color: "var(--text-primary)" } : undefined}
              title="Otomatis ikuti baris terbaru di bawah"
            >
              <ArrowDownToLine className="w-3.5 h-3.5" />
              <span>{autoScroll ? "Auto-Scroll ON" : "Ke Bawah"}</span>
            </button>

            {/* Filter Protokol */}
            <div className="inline-flex rounded-lg border border-[var(--glass-border)] overflow-hidden text-xs font-semibold">
              {(["ALL", "SAE", "ISO"] as const).map((p) => (
                <button
                  key={p}
                  type="button"
                  onClick={() => setProtoFilter(p)}
                  className={`px-2.5 py-1.5 transition-colors cursor-pointer ${
                    protoFilter === p
                      ? "bg-cat-yellow text-slate-950 font-bold"
                      : "hover:bg-slate-500/10"
                  }`}
                  style={protoFilter !== p ? { color: "var(--text-secondary)" } : undefined}
                >
                  {p === "ALL" ? "Semua" : p}
                </button>
              ))}
            </div>

            {/* Filter Parameter */}
            <select
              aria-label="Filter Parameter"
              value={paramFilter}
              onChange={(e) =>
                setParamFilter(e.target.value as (typeof PARAM_OPTIONS)[number])
              }
              className="min-h-[36px] px-2.5 rounded-lg text-xs font-semibold glass-subtle border border-[var(--glass-border)] cursor-pointer"
              style={{ color: "var(--text-primary)" }}
            >
              {PARAM_OPTIONS.map((opt) => (
                <option key={opt} value={opt} className="bg-slate-900 text-white">
                  {opt === "ALL" ? "Semua Parameter (6)" : `Param: ${opt}`}
                </option>
              ))}
            </select>
          </div>

          <div className="flex items-center gap-2">
            <span
              className="text-xs font-mono"
              style={{ color: "var(--text-muted)" }}
            >
              {filteredRows.length} / {rows.length} frame
            </span>

            <button
              type="button"
              onClick={handleExportCsv}
              disabled={filteredRows.length === 0}
              className="min-h-[36px] px-3 rounded-lg text-xs font-semibold glass-subtle border border-[var(--glass-border)] inline-flex items-center gap-1.5 hover:bg-slate-500/10 disabled:opacity-40 disabled:cursor-not-allowed cursor-pointer"
              style={{ color: "var(--text-primary)" }}
              title="Unduh trace log sebagai CSV"
            >
              <Download className="w-3.5 h-3.5" />
              <span>CSV</span>
            </button>

            <button
              type="button"
              onClick={handleClear}
              disabled={rows.length === 0}
              className="min-h-[36px] px-2.5 rounded-lg text-xs font-semibold glass-subtle border border-[var(--glass-border)] inline-flex items-center gap-1 hover:text-rose-500 disabled:opacity-40 disabled:cursor-not-allowed cursor-pointer"
              style={{ color: "var(--text-muted)" }}
              title="Bersihkan log"
              aria-label="Bersihkan log"
            >
              <Trash2 className="w-3.5 h-3.5" />
            </button>
          </div>
        </section>

        {/* Panel Trace Cangaroo / SavvyCAN */}
        <section className="glass-card flex-1 flex flex-col overflow-hidden border border-[var(--glass-border)] min-h-[420px] h-[calc(100vh-195px)]">
          {/* Header Kolom Sticky */}
          <div className="overflow-x-auto flex-1 flex flex-col min-h-0">
            <div className="min-w-[760px] flex-1 flex flex-col min-h-0">
              <div className="grid grid-cols-[58px_108px_58px_52px_104px_42px_210px_1fr] gap-2 px-3 py-2 text-[11px] font-mono font-bold uppercase tracking-wider border-b border-[var(--glass-border)] bg-slate-900/5 dark:bg-slate-950/60 shrink-0"
                   style={{ color: "var(--text-muted)" }}>
                <span>#</span>
                <span>Time</span>
                <span>Proto</span>
                <span>Type</span>
                <span>CAN ID</span>
                <span>DLC</span>
                <span>Data (Hex 8-Byte)</span>
                <span>Param (PGN/PID)</span>
              </div>

              {/* Scrollable Flowing Rows */}
              <div
                ref={scrollRef}
                onScroll={handleTraceScroll}
                className="flex-1 overflow-y-auto font-mono text-xs divide-y divide-slate-200/40 dark:divide-slate-800/60"
                style={{ fontVariantNumeric: "tabular-nums" }}
              >
                {filteredRows.length === 0 ? (
                  <div className="h-full min-h-[300px] flex flex-col items-center justify-center gap-2 p-6 text-center">
                    <Terminal
                      className="w-8 h-8 opacity-40"
                      style={{ color: "var(--text-muted)" }}
                    />
                    <p
                      className="text-sm font-sans font-semibold"
                      style={{ color: "var(--text-primary)" }}
                    >
                      {mqttConnected
                        ? "Menunggu frame CAN dari Node 3..."
                        : "Menghubungkan ke broker MQTT..."}
                    </p>
                    <p
                      className="text-xs font-sans max-w-md"
                      style={{ color: "var(--text-muted)" }}
                    >
                      Batch 6 frame mentah CAN akan mengalir otomatis setiap 2 detik pada topik{" "}
                      <code className="font-mono">cat950l/canraw</code>.
                    </p>
                  </div>
                ) : (
                  filteredRows.map((row) => (
                    <div
                      key={`${row.seq}-${row.ts}`}
                      className="grid grid-cols-[58px_108px_58px_52px_104px_42px_210px_1fr] gap-2 px-3 py-1.5 items-center hover:bg-slate-500/[0.06] transition-colors"
                    >
                      <span style={{ color: "var(--text-muted)" }}>
                        {String(row.seq).padStart(4, "0")}
                      </span>
                      <span style={{ color: "var(--text-secondary)" }}>
                        {formatTraceClock(row.ts)}
                      </span>
                      <span>
                        <span
                          className={`inline-block px-1.5 py-0.5 rounded text-[10px] font-bold ${
                            row.proto === "ISO"
                              ? "bg-sky-500/15 text-sky-700 dark:text-sky-300"
                              : "bg-amber-500/15 text-amber-800 dark:text-amber-300"
                          }`}
                        >
                          {row.proto}
                        </span>
                      </span>
                      <span
                        className="text-[11px]"
                        style={{ color: "var(--text-muted)" }}
                      >
                        {row.frameType}
                      </span>
                      <span className="font-semibold text-emerald-700 dark:text-emerald-400">
                        {row.canId}
                      </span>
                      <span style={{ color: "var(--text-secondary)" }}>
                        {row.dlc}
                      </span>
                      <span className="font-semibold tracking-wide text-slate-900 dark:text-amber-200">
                        {row.hex}
                      </span>
                      <span style={{ color: "var(--text-secondary)" }}>
                        <strong style={{ color: "var(--text-primary)" }}>
                          {row.param}
                        </strong>{" "}
                        <span style={{ color: "var(--text-muted)" }}>
                          ({row.code})
                        </span>
                      </span>
                    </div>
                  ))
                )}
              </div>
            </div>
          </div>
        </section>
      </main>

      <SideMenu
        isOpen={sideMenuOpen}
        onClose={() => setSideMenuOpen(false)}
        user={user}
        activePath="/logs"
        theme={theme}
        onOpenChangePassword={() => setChangePasswordOpen(true)}
        onLogout={logout}
      />

      <ChangePasswordModal
        isOpen={changePasswordOpen}
        onClose={() => setChangePasswordOpen(false)}
        token={token}
      />
    </div>
  );
}
