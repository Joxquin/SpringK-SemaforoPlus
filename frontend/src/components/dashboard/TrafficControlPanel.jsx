import { useEffect, useState } from 'react'
import { Check, Clock, Hand, Sliders, Zap } from 'lucide-react'
import { api } from '@/services/api'
import { Card } from '@/components/ui/Card'
import { Badge } from '@/components/ui/Badge'
import { Button } from '@/components/ui/Button'

const MODES = [
  { id: 'ADAPTATIVO', label: 'Adaptativo (IA)' },
  { id: 'FIJO', label: 'Fijo' },
  { id: 'MANUAL', label: 'Manual' },
]

const LIGHT_OPTIONS = [
  { id: 'RED', label: 'Rojo', dotClass: 'bg-red-500' },
  { id: 'YELLOW', label: 'Ámbar', dotClass: 'bg-amber-400' },
  { id: 'GREEN', label: 'Verde', dotClass: 'bg-emerald-500' },
]

export function TrafficControlPanel({ mode, onModeChange, onUpdated }) {
  const [config, setConfig] = useState(null)
  const [sem1Sec, setSem1Sec] = useState(25)
  const [sem2Sec, setSem2Sec] = useState(25)
  const [yellowSec, setYellowSec] = useState(3)
  const [allRedSec, setAllRedSec] = useState(2)
  const [saving, setSaving] = useState(false)
  const [feedback, setFeedback] = useState('')

  const loadConfig = async () => {
    try {
      const cfg = await api.getTrafficConfig()
      setConfig(cfg)
      setYellowSec(cfg.yellowSeconds ?? 3)
      setAllRedSec(cfg.allRedSeconds ?? 2)
      if (cfg?.mode === 'MANUAL') {
        setSem1Sec(cfg.manualSem1Seconds ?? 25)
        setSem2Sec(cfg.manualSem2Seconds ?? 25)
      } else {
        setSem1Sec(cfg.fixedSem1Green ?? 25)
        setSem2Sec(cfg.fixedSem2Green ?? 25)
      }
    } catch {}
  }

  useEffect(() => {
    loadConfig()
  }, [mode])

  const handleSelectMode = async (nextMode) => {
    setSaving(true)
    try {
      const res = await api.setMode(nextMode)
      onModeChange?.(res.mode)
      setFeedback(`Modo cambiado a ${res.mode}`)
      await loadConfig()
      onUpdated?.()
    } finally {
      setSaving(false)
    }
  }

  const handleColorClick = async (semIndex, color) => {
    setSaving(true)
    try {
      const nextS1 = semIndex === 1 ? color : config?.manualSem1State || 'RED'
      const nextS2 = semIndex === 2 ? color : config?.manualSem2State || 'RED'
      const res = await api.setManualColors(nextS1, nextS2)
      setConfig(res)
      onModeChange?.(res.mode)
      setFeedback(`Colores aplicados: SEM-01 ${res.manualSem1State} · SEM-02 ${res.manualSem2State}`)
      onUpdated?.()
    } finally {
      setSaving(false)
    }
  }

  const handleSaveTimings = async (e) => {
    e.preventDefault()
    setSaving(true)
    try {
      const targetMode = mode === 'MANUAL' ? 'MANUAL' : 'FIJO'
      const s1 = Math.max(5, Math.min(120, Number(sem1Sec) || 25))
      const s2 = Math.max(5, Math.min(120, Number(sem2Sec) || 25))
      const y = Math.max(1, Math.min(30, Number(yellowSec) || 3))
      const r = Math.max(1, Math.min(30, Number(allRedSec) || 2))
      const res = await api.setTrafficTimings(targetMode, s1, s2, y, r)
      setConfig(res)
      setSem1Sec(s1)
      setSem2Sec(s2)
      setYellowSec(y)
      setAllRedSec(r)
      setFeedback(`Tiempos guardados (${targetMode}): Verde ${s1}s/${s2}s · Ámbar ${y}s · Rojo ${r}s`)
      onUpdated?.()
    } finally {
      setSaving(false)
    }
  }

  return (
    <Card className="p-6 space-y-5">
      <div className="flex flex-col sm:flex-row sm:items-center justify-between gap-4">
        <div className="flex items-center gap-3">
          <div className="w-11 h-11 rounded-2xl bg-[var(--primary-container)] text-[var(--primary)] flex items-center justify-center shrink-0">
            {mode === 'MANUAL' ? <Hand className="w-5 h-5" /> : <Sliders className="w-5 h-5" />}
          </div>
          <div>
            <h3 className="text-lg font-bold">Control de Modo y Tiempos</h3>
            <p className="text-xs text-[var(--on-surface-variant)]">
              Cambia entre Adaptativo (YOLOv8), Fijo o Manual para controlar los LEDs del ESP32
            </p>
          </div>
        </div>

        <div className="flex flex-wrap gap-2">
          {MODES.map((m) => (
            <Button
              key={m.id}
              size="sm"
              disabled={saving}
              variant={mode === m.id ? 'filled' : 'outlined'}
              onClick={() => handleSelectMode(m.id)}
            >
              <Zap className="w-3.5 h-3.5" />
              {m.label}
            </Button>
          ))}
        </div>
      </div>

      {mode === 'MANUAL' && (
        <div className="grid grid-cols-1 md:grid-cols-2 gap-4 pt-2">
          <div className="rounded-2xl bg-[var(--surface-container-low)] p-4 space-y-3">
            <div className="flex items-center justify-between">
              <span className="text-sm font-bold">SEM-01 · Av. Ejército (Norte)</span>
              <Badge variant="outline">{config?.manualSem1State || 'GREEN'}</Badge>
            </div>
            <div className="grid grid-cols-3 gap-2">
              {LIGHT_OPTIONS.map((opt) => {
                const active = (config?.manualSem1State || 'GREEN') === opt.id
                return (
                  <Button
                    key={opt.id}
                    size="sm"
                    disabled={saving}
                    variant={active ? 'filled' : 'outlined'}
                    onClick={() => handleColorClick(1, opt.id)}
                  >
                    <span className={`w-2.5 h-2.5 rounded-full ${opt.dotClass}`} />
                    {opt.label}
                  </Button>
                )
              })}
            </div>
          </div>

          <div className="rounded-2xl bg-[var(--surface-container-low)] p-4 space-y-3">
            <div className="flex items-center justify-between">
              <span className="text-sm font-bold">SEM-02 · Calle Los Arces (Este)</span>
              <Badge variant="outline">{config?.manualSem2State || 'RED'}</Badge>
            </div>
            <div className="grid grid-cols-3 gap-2">
              {LIGHT_OPTIONS.map((opt) => {
                const active = (config?.manualSem2State || 'RED') === opt.id
                return (
                  <Button
                    key={opt.id}
                    size="sm"
                    disabled={saving}
                    variant={active ? 'filled' : 'outlined'}
                    onClick={() => handleColorClick(2, opt.id)}
                  >
                    <span className={`w-2.5 h-2.5 rounded-full ${opt.dotClass}`} />
                    {opt.label}
                  </Button>
                )
              })}
            </div>
          </div>
        </div>
      )}

      {(mode === 'FIJO' || mode === 'MANUAL') && (
        <form
          onSubmit={handleSaveTimings}
          className="rounded-2xl bg-[var(--surface-container-low)] p-4 flex flex-col lg:flex-row lg:items-end justify-between gap-4"
        >
          <div className="grid grid-cols-2 sm:grid-cols-4 gap-3 flex-1">
            <label className="space-y-1.5">
              <span className="text-xs font-semibold text-[var(--on-surface-variant)] flex items-center gap-1.5">
                <span className="w-2 h-2 rounded-full bg-emerald-500" />
                Verde SEM-01 (s)
              </span>
              <input
                type="number"
                min={5}
                max={120}
                value={sem1Sec}
                onChange={(e) => setSem1Sec(e.target.value)}
                className="w-full rounded-xl border border-[var(--outline-variant)] bg-[var(--surface)] px-3 py-2 text-sm font-bold"
              />
            </label>

            <label className="space-y-1.5">
              <span className="text-xs font-semibold text-[var(--on-surface-variant)] flex items-center gap-1.5">
                <span className="w-2 h-2 rounded-full bg-emerald-500" />
                Verde SEM-02 (s)
              </span>
              <input
                type="number"
                min={5}
                max={120}
                value={sem2Sec}
                onChange={(e) => setSem2Sec(e.target.value)}
                className="w-full rounded-xl border border-[var(--outline-variant)] bg-[var(--surface)] px-3 py-2 text-sm font-bold"
              />
            </label>

            <label className="space-y-1.5">
              <span className="text-xs font-semibold text-[var(--on-surface-variant)] flex items-center gap-1.5">
                <span className="w-2 h-2 rounded-full bg-amber-400" />
                Ámbar / Amar. (s)
              </span>
              <input
                type="number"
                min={1}
                max={30}
                value={yellowSec}
                onChange={(e) => setYellowSec(e.target.value)}
                className="w-full rounded-xl border border-[var(--outline-variant)] bg-[var(--surface)] px-3 py-2 text-sm font-bold"
              />
            </label>

            <label className="space-y-1.5">
              <span className="text-xs font-semibold text-[var(--on-surface-variant)] flex items-center gap-1.5">
                <span className="w-2 h-2 rounded-full bg-red-500" />
                Rojo / Despeje (s)
              </span>
              <input
                type="number"
                min={1}
                max={30}
                value={allRedSec}
                onChange={(e) => setAllRedSec(e.target.value)}
                className="w-full rounded-xl border border-[var(--outline-variant)] bg-[var(--surface)] px-3 py-2 text-sm font-bold"
              />
            </label>
          </div>

          <Button type="submit" size="sm" disabled={saving} className="shrink-0">
            <Check className="w-4 h-4" />
            Aplicar Tiempos ({mode})
          </Button>
        </form>
      )}

      {feedback && (
        <p className="text-xs font-semibold text-[var(--primary)]">{feedback}</p>
      )}
    </Card>
  )
}
