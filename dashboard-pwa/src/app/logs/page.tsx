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
  Loader2,
  Terminal,
} from "lucide-react";
import { useAuth } from "@/lib/authContext";
import { createBrowserMqttClient } from "@/lib/mqttClient";
import { ConnectionStatus } from "@/components/ConnectionStatus";
import { SideMenu } from "@/components/SideMenu";
import { ChangePasswordModal } from "@/components/ChangePasswordModal";

interface BrokerConfig {
  host: string;
  port: number;
  username: string;
  password: string;
  topicTelemetry: string;
  topicStatus: string;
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
    process.env.NEXT_PUBLIC_MQTT_TOPIC_TELEMETRY || "wl18t/telemetry",
  topicStatus:
    process.env.NEXT_PUBLIC_MQTT_TOPIC_STATUS || "wl18t/status",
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
  const [gatewayOnline, setGatewayOnline] = useState(false);
  const [secondsSinceData, setSecondsSinceData] = useState<number | null>(null);
  const [packetCount, setPacketCount] = useState(0);

  const [rows, setRows] = useState<CanRawRow[]>([]);
  const [paused, setPaused] = useState(false);
  const [autoScroll, setAutoScroll] = useState(true);
  const [protoFilter, setProtoFilter] = useState<"ALL" | "SAE" | "ISO">("ALL");
  const [paramFilter, setParamFilter] = useState<(typeof PARAM_OPTIONS)[number]>("ALL");
  const [activeProto, setActiveProto] = useState<"SAE" | "ISO" | null>(null);

  const seqRef = useRef<number>(0);
  const lastDataMsRef = useRef<number | null>(null);
  const packetCountRef = useRef<number>(0);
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

  // Timer 1 detik untuk menghitung umur data terakhir (identik dengan Dashboard Utama)
  useEffect(() => {
    const timer = setInterval(() => {
      if (lastDataMsRef.current !== null) {
        const elapsed = Math.max(0, Math.floor((Date.now() - lastDataMsRef.current) / 1000));
        setSecondsSinceData(elapsed);
      }
    }, 1000);
    return () => clearInterval(timer);
  }, []);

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
          topicTelemetry:
            parsed.topicTelemetry && !parsed.topicTelemetry.trim().startsWith("cat950l/")
              ? parsed.topicTelemetry
              : DEFAULT_BROKER.topicTelemetry,
          topicStatus:
            parsed.topicStatus && !parsed.topicStatus.trim().startsWith("cat950l/")
              ? parsed.topicStatus
              : DEFAULT_BROKER.topicStatus,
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

  const topicCanRaw = useMemo(() => {
    const topicBase = (broker.topicTelemetry || "wl18t/telemetry").trim();
    return topicBase.endsWith("/telemetry")
      ? topicBase.replace(/\/telemetry$/, "/canraw")
      : "wl18t/canraw";
  }, [broker.topicTelemetry]);

  // Subscribe ke topik wl18t/canraw & wl18t/status
  useEffect(() => {
    if (!user) return;

    const topicStatus = (broker.topicStatus || "wl18t/status").trim();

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
        client?.subscribe([topicCanRaw, topicStatus], { qos: 0 });
      });

      client.on("close", () => setMqttConnected(false));
      client.on("offline", () => setMqttConnected(false));
      client.on("error", () => setMqttConnected(false));

      client.on("message", (topic, message) => {
        const payloadStr = message.toString();

        if (topic === topicStatus || topic.endsWith("/status")) {
          try {
            const stObj = JSON.parse(payloadStr);
            setGatewayOnline(stObj?.status === "online");
          } catch {
            setGatewayOnline(payloadStr.includes("online"));
          }
          return;
        }

        if (topic !== topicCanRaw && !topic.endsWith("/canraw")) return;

        try {
          const batch = JSON.parse(payloadStr) as IncomingRawBatch;
          if (!batch || !Array.isArray(batch.f) || batch.f.length === 0) return;

          const now = Date.now();
          lastDataMsRef.current = now;
          setSecondsSinceData(0);
          setGatewayOnline(true);
          packetCountRef.current += 1;
          setPacketCount(packetCountRef.current);

          if (pausedRef.current) return;

          const proto: "SAE" | "ISO" = batch.proto === "ISO" ? "ISO" : "SAE";
          const frameType: "EXT" | "STD" = proto === "ISO" ? "STD" : "EXT";

          const incoming: CanRawRow[] = batch.f.map((item, idx) => {
            seqRef.current += 1;
            return {
              seq: seqRef.current,
              ts: now + idx,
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
  }, [user, broker, topicCanRaw]);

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
    }
  }, [autoScroll]);

  const toggleAutoScroll = useCallback(() => {
    setAutoScroll((prev) => {
      const next = !prev;
      if (next && scrollRef.current) {
        scrollRef.current.scrollTop = scrollRef.current.scrollHeight;
      }
      return next;
    });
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

  const hasLiveData = mqttConnected && secondsSinceData !== null && secondsSinceData <= 5;
  const btn =
    "min-h-[34px] sm:min-h-[42px] px-2.5 sm:px-3.5 rounded-lg text-xs sm:text-sm font-semibold inline-flex items-center gap-1.5 sm:gap-2 transition-colors";

  if (authLoading || !user) {
    return (
      <div className="min-h-screen flex items-center justify-center">
        <Loader2 className="w-7 h-7 animate-spin text-cat-yellow" />
      </div>
    );
  }

  return (
    <div className="min-h-screen w-full flex flex-col">
      {/* Header (Full Width, sejajar dengan Dashboard Utama) */}
      <header className="glass-elevated shrink-0 px-3 py-2 sm:px-6 sm:py-3 flex flex-wrap items-center justify-between gap-2 sm:gap-3 z-20 border-b border-[var(--glass-border)]">
        <div className="flex items-center gap-2 sm:gap-3 min-w-0">
          <button
            type="button"
            onClick={() => setSideMenuOpen(true)}
            className="p-1.5 sm:p-2 rounded-lg glass-subtle hover:bg-slate-500/10 active:scale-95 transition-all text-cat-yellow flex items-center justify-center min-w-[38px] min-h-[38px] cursor-pointer"
            aria-label="Buka Menu Samping"
            title="Menu Samping"
          >
            <ChevronRight className="w-5 h-5 text-cat-yellow" />
          </button>

          <div className="flex items-center justify-center shrink-0">
            <img
              src="/can-logo.png"
              alt="CAN Logo"
              className="h-7 sm:h-8 w-auto object-contain dark:hidden"
            />
            <img
              src="/can-logo-dark.png"
              alt="CAN Logo"
              className="h-7 sm:h-8 w-auto object-contain hidden dark:block"
            />
          </div>

          <div className="min-w-0">
            <h1
              className="text-sm sm:text-lg lg:text-xl font-bold truncate leading-tight"
              style={{ color: "var(--text-primary)" }}
            >
              Log Data CAN
            </h1>
            <p
              className="text-[10px] sm:text-xs truncate"
              style={{ color: "var(--text-muted)" }}
            >
              CAN Trace Monitor (SAE J1939 &amp; ISO 15765-4)
            </p>
          </div>
        </div>

        <div className="flex flex-wrap items-center gap-1.5 sm:gap-2">
          <ConnectionStatus
            mqttConnected={mqttConnected}
            gatewayOnline={gatewayOnline}
            brokerHost={broker.host}
            topicName={topicCanRaw}
            secondsSinceData={secondsSinceData}
            packetCount={packetCount}
          />

          {activeProto && hasLiveData && (
            <span
              className={`min-h-[34px] sm:min-h-[42px] w-[96px] justify-center rounded-lg text-xs font-bold inline-flex items-center border shrink-0 ${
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
            className={`${btn} glass-subtle cursor-pointer`}
            style={{ color: "var(--text-primary)" }}
            aria-label={theme === "light" ? "Ganti ke tampilan gelap" : "Ganti ke tampilan terang"}
            title={theme === "light" ? "Tampilan gelap" : "Tampilan terang"}
          >
            {theme === "light" ? (
              <Moon className="w-3.5 h-3.5 sm:w-4 sm:h-4" />
            ) : (
              <Sun className="w-3.5 h-3.5 sm:w-4 sm:h-4 text-amber-400" />
            )}
          </button>
        </div>
      </header>

      {/* Main Trace Workspace (Full Width, sejajar dengan Dashboard Utama) */}
      <main className="flex-1 w-full p-2 sm:p-4 flex flex-col gap-2 sm:gap-3.5 min-h-0">
        {/* Toolbar Kontrol */}
        <section className="glass-card p-3 flex flex-wrap items-center justify-between gap-2.5">
          <div className="flex flex-wrap items-center gap-2">
            <button
              type="button"
              onClick={() => setPaused((p) => !p)}
              className={`min-h-[36px] w-[92px] justify-center rounded-lg text-xs font-bold inline-flex items-center gap-1.5 transition-colors cursor-pointer shrink-0 ${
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
              onClick={toggleAutoScroll}
              className={`min-h-[36px] w-[146px] justify-center rounded-lg text-xs font-bold inline-flex items-center gap-1.5 border transition-colors cursor-pointer shrink-0 ${
                autoScroll
                  ? "bg-sky-500/15 text-sky-700 dark:text-sky-300 border-sky-500/35 hover:bg-sky-500/20"
                  : "bg-rose-500/15 text-rose-700 dark:text-rose-300 border-rose-500/35 hover:bg-rose-500/20"
              }`}
              title={
                autoScroll
                  ? "Auto-Scroll aktif (klik untuk mematikan)"
                  : "Auto-Scroll mati (klik untuk mengaktifkan)"
              }
            >
              <ArrowDownToLine className="w-3.5 h-3.5" />
              <span>{autoScroll ? "Auto-Scroll ON" : "Auto-Scroll OFF"}</span>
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
              className="inline-block w-[112px] text-right text-xs font-medium tabular-nums shrink-0"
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

        {/* Panel Trace Cangaroo / SavvyCAN (Font utama aplikasi + tabular-nums) */}
        <section className="glass-card flex-1 flex flex-col overflow-hidden border border-[var(--glass-border)] min-h-[420px] h-[calc(100vh-195px)]">
          <div className="overflow-x-auto flex-1 flex flex-col min-h-0">
            <div className="min-w-[780px] flex-1 flex flex-col min-h-0">
              <div
                className="grid grid-cols-[64px_118px_64px_56px_114px_46px_230px_1fr] gap-2 px-3 py-2.5 text-xs font-bold uppercase tracking-wider border-b border-[var(--glass-border)] bg-slate-900/5 dark:bg-slate-950/60 shrink-0"
                style={{ color: "var(--text-muted)" }}
              >
                <span>#</span>
                <span>Time</span>
                <span>Proto</span>
                <span>Type</span>
                <span>CAN ID</span>
                <span>DLC</span>
                <span>Data (Hex 8-Byte)</span>
                <span>Param (PGN/PID)</span>
              </div>

              <div
                ref={scrollRef}
                onScroll={handleTraceScroll}
                className="flex-1 overflow-y-auto text-xs sm:text-sm tabular-nums divide-y divide-slate-200/40 dark:divide-slate-800/60"
              >
                {filteredRows.length === 0 ? (
                  <div className="h-full min-h-[300px] flex flex-col items-center justify-center gap-2 p-6 text-center">
                    <Terminal
                      className="w-8 h-8 opacity-40"
                      style={{ color: "var(--text-muted)" }}
                    />
                    <p
                      className="text-sm font-semibold"
                      style={{ color: "var(--text-primary)" }}
                    >
                      {hasLiveData
                        ? "Data masuk, tidak ada frame yang cocok dengan filter."
                        : "Belum ada data CAN masuk dari Node 3"}
                    </p>
                    <p
                      className="text-xs max-w-md"
                      style={{ color: "var(--text-muted)" }}
                    >
                      Batch 6 frame mentah CAN akan mengalir otomatis ke bawah setiap 2 detik pada topik{" "}
                      <span className="font-semibold" style={{ color: "var(--text-primary)" }}>
                        {topicCanRaw}
                      </span>
                      .
                    </p>
                  </div>
                ) : (
                  filteredRows.map((row) => (
                    <div
                      key={`${row.seq}-${row.ts}`}
                      className="grid grid-cols-[64px_118px_64px_56px_114px_46px_230px_1fr] gap-2 px-3 py-1.5 items-center hover:bg-slate-500/[0.06] transition-colors"
                    >
                      <span style={{ color: "var(--text-muted)" }}>
                        {String(row.seq).padStart(4, "0")}
                      </span>
                      <span style={{ color: "var(--text-secondary)" }}>
                        {formatTraceClock(row.ts)}
                      </span>
                      <span>
                        <span
                          className={`inline-block px-2 py-0.5 rounded text-[11px] font-bold ${
                            row.proto === "ISO"
                              ? "bg-sky-500/15 text-sky-700 dark:text-sky-300"
                              : "bg-amber-500/15 text-amber-800 dark:text-amber-300"
                          }`}
                        >
                          {row.proto}
                        </span>
                      </span>
                      <span
                        className="text-xs"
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
