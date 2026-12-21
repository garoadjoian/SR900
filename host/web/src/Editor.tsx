import { useState } from "react";
import type { Channel } from "./types";

interface EditorProps {
  channel: Channel;
  value: number | null;
  error: string;
  onCancel: () => void;
  onApply: (value: number) => void;
}

export function Editor({ channel, value, error, onCancel, onApply }: EditorProps) {
  const [draft, setDraft] = useState(value ?? channel.min ?? 0);

  return (
    <div className="modal-backdrop" onClick={onCancel}>
      <div className="modal" onClick={(event) => event.stopPropagation()} role="dialog" aria-modal="true">
        <p className="eyebrow">Set command</p>
        <h2>{channel.name}</h2>
        {channel.hint ? <p className="hint">{channel.hint}</p> : null}
        {channel.kind === "enum" ? (
          <div className="choice-row">
            {channel.options.map((option) => (
              <button
                key={option.value}
                type="button"
                className={draft === option.value ? "choice selected" : "choice"}
                onClick={() => setDraft(option.value)}
              >
                {option.label}
              </button>
            ))}
          </div>
        ) : (
          <div className="stepper">
            <button
              type="button"
              onClick={() => setDraft((current) => Math.max(channel.min ?? current, current - 1))}
            >
              −
            </button>
            <input
              type="number"
              min={channel.min ?? undefined}
              max={channel.max ?? undefined}
              value={draft}
              onChange={(event) => setDraft(Number(event.target.value))}
            />
            <button
              type="button"
              onClick={() => setDraft((current) => Math.min(channel.max ?? current, current + 1))}
            >
              +
            </button>
          </div>
        )}
        {error ? <p className="error">{error}</p> : null}
        <div className="modal-actions">
          <button type="button" className="ghost" onClick={onCancel}>
            Cancel
          </button>
          <button type="button" className="primary" onClick={() => onApply(draft)}>
            Apply
          </button>
        </div>
      </div>
    </div>
  );
}
