#!/usr/bin/env python3
"""
ESP32-S3 Camera Stream Receiver - MAX FPS MODE
Optimized for: VGA 640x480, JPEG Q12, 3 buffers
Shows live video with FPS counter
Press 'q' to quit
"""

import cv2
import time
import numpy as np


def main():
    # ===== CONFIGURATION =====
    esp32_ip = "192.168.1.173"  # UPDATE THIS to your ESP32 IP
    stream_url = f"http://{esp32_ip}/stream"
    
    print("=" * 70)
    print("🚀 ESP32-S3 Camera Stream Receiver - MAX FPS MODE")
    print("=" * 70)
    print(f"📡 ESP32 IP: {esp32_ip}")
    print(f"🌐 Stream URL: {stream_url}")
    print(f"📺 Display: ON (cv2.imshow)")
    print(f"⚙️  Expected: VGA 640x480, JPEG Q12, 3 buffers")
    print(f"⌨️  Press 'q' to quit or Ctrl+C to stop")
    print("=" * 70)
    print()
    
    # Connect to stream
    print(f"⏳ Connecting to {stream_url} ...")
    cap = cv2.VideoCapture(stream_url)
    
    if not cap.isOpened():
        print("❌ ERROR: Cannot connect to ESP32 stream.")
        print("   Check:")
        print("   1. ESP32 is powered on and running")
        print("   2. IP address is correct")
        print("   3. Both devices on same WiFi network")
        print("   4. Try accessing http://" + esp32_ip + " in browser")
        return
    
    print("✅ Connected successfully!")
    print()
    
    # FPS tracking
    frame_count = 0
    fps_start_time = time.time()
    fps = 0.0
    fps_update_interval = 30  # Update FPS every 30 frames
    
    # Stats tracking
    total_bytes = 0
    start_time = time.time()
    
    try:
        while True:
            # Read frame
            ret, frame = cap.read()
            
            if not ret:
                print("⚠️  WARNING: Stream read failed. Stopping...")
                break
            
            frame_count += 1
            total_bytes += frame.nbytes
            
            # Calculate FPS every N frames
            if frame_count % fps_update_interval == 0:
                elapsed = time.time() - fps_start_time
                if elapsed > 0:
                    fps = fps_update_interval / elapsed
                fps_start_time = time.time()
            
            # Add FPS overlay to frame
            height, width = frame.shape[:2]
            
            # Create semi-transparent overlay for stats
            overlay = frame.copy()
            cv2.rectangle(overlay, (5, 5), (250, 100), (0, 0, 0), -1)
            frame = cv2.addWeighted(frame, 0.7, overlay, 0.3, 0)
            
            # Draw stats text
            cv2.putText(frame, f"FPS: {fps:.1f}", (10, 30), 
                       cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0, 255, 0), 2)
            cv2.putText(frame, f"Resolution: {width}x{height}", (10, 55), 
                       cv2.FONT_HERSHEY_SIMPLEX, 0.5, (255, 255, 255), 1)
            cv2.putText(frame, f"Frame: {frame_count}", (10, 80), 
                       cv2.FONT_HERSHEY_SIMPLEX, 0.5, (255, 255, 255), 1)
            
            # Display frame
            cv2.imshow("ESP32-S3 Camera Stream (Press 'q' to quit)", frame)
            
            # Check for quit key
            key = cv2.waitKey(1) & 0xFF
            if key == ord('q'):
                print("\n🛑 Stopped by user (pressed 'q')")
                break
            
            # Log stats every 30 frames
            if frame_count % 30 == 0:
                mbps = (total_bytes * 8 / 1_000_000) / (time.time() - start_time)
                print(f"📊 FPS: {fps:5.1f} | {width}x{height} | "
                      f"Frame: {frame_count:5d} | {mbps:.2f} Mbps")
    
    except KeyboardInterrupt:
        print("\n🛑 Stopped by user (Ctrl+C)")
    
    except Exception as e:
        print(f"\n❌ Error: {e}")
    
    finally:
        # Cleanup
        cap.release()
        cv2.destroyAllWindows()
        
        # Final statistics
        total_time = time.time() - start_time
        avg_fps = frame_count / total_time if total_time > 0 else 0
        avg_mbps = (total_bytes * 8 / 1_000_000) / total_time if total_time > 0 else 0
        
        print()
        print("=" * 70)
        print("📊 Final Statistics:")
        print(f"   Total frames: {frame_count}")
        print(f"   Total time: {total_time:.1f} seconds")
        print(f"   Average FPS: {avg_fps:.1f}")
        print(f"   Average bandwidth: {avg_mbps:.2f} Mbps")
        print(f"   Total data: {total_bytes / 1_000_000:.1f} MB")
        print("=" * 70)


if __name__ == "__main__":
    main()